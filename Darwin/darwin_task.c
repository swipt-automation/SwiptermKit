#include "darwin_procinfo.h"

#include <stdlib.h>
#include <string.h>

// Task read ports of container processes. Each name is a dead name of the host task, so it cannot collide with a host
// port the guest holds; the entry ties it to the process that asked and the process it names.
typedef struct task_port {
    mach_port_name_t name;
    darwin_container *container;
    uint64_t holder;
    uint64_t target;
    struct task_port *next;
} task_port;

static pthread_mutex_t task_ports_lock = PTHREAD_MUTEX_INITIALIZER;
static task_port *task_ports;

static bool serial_alive_locked(darwin_container *container, uint64_t serial) {
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->serial == serial && process->state == DARWIN_PROCESS_RUNNING) {
            return true;
        }
    }
    return false;
}

// Drops the names whose holder has ended. Called with the container lock held.
static void task_ports_collect_locked(darwin_container *container) {
    pthread_mutex_lock(&task_ports_lock);
    for (task_port **link = &task_ports; *link != nullptr;) {
        task_port *port = *link;
        if (port->container != container || serial_alive_locked(container, port->holder)) {
            link = &port->next;
            continue;
        }
        *link = port->next;
        mach_port_deallocate(mach_task_self(), port->name);
        free(port);
    }
    pthread_mutex_unlock(&task_ports_lock);
}

// The serial of the process that `name` of the current process names, or 0.
static uint64_t task_port_target(mach_port_name_t name) {
    uint64_t holder = darwin_process_current()->serial;
    uint64_t target = 0;
    pthread_mutex_lock(&task_ports_lock);
    for (task_port *port = task_ports; port != nullptr; port = port->next) {
        if (port->name == name && port->holder == holder) {
            target = port->target;
            break;
        }
    }
    pthread_mutex_unlock(&task_ports_lock);
    return target;
}

static darwin_process *process_by_serial_locked(darwin_container *container, uint64_t serial) {
    for (darwin_process *process = container->processes; process != nullptr; process = process->next) {
        if (process->serial == serial && process->state == DARWIN_PROCESS_RUNNING) {
            return process;
        }
    }
    return nullptr;
}

kern_return_t shim_task_read_for_pid(mach_port_t task, int pid, mach_port_t *target) {
    if (task != mach_task_self()) {
        return KERN_FAILURE;
    }
    darwin_process *current = darwin_process_current();
    darwin_container *container = current->container;
    pthread_mutex_lock(&container->lock);
    task_ports_collect_locked(container);
    darwin_process *process = darwin_procinfo_find_locked(container, pid, false);
    if (process == nullptr || !darwin_procinfo_permitted(process)) {
        pthread_mutex_unlock(&container->lock);
        return KERN_FAILURE;
    }
    uint64_t serial = process->serial;
    pthread_mutex_unlock(&container->lock);
    mach_port_name_t name;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_DEAD_NAME, &name) != KERN_SUCCESS) {
        return KERN_RESOURCE_SHORTAGE;
    }
    task_port *port = malloc(sizeof(*port));
    *port = (task_port){.name = name, .container = container, .holder = current->serial, .target = serial};
    pthread_mutex_lock(&task_ports_lock);
    port->next = task_ports;
    task_ports = port;
    pthread_mutex_unlock(&task_ports_lock);
    *target = name;
    return KERN_SUCCESS;
}
DARWIN_SHIM(task_read_for_pid)

kern_return_t shim_mach_port_deallocate(ipc_space_t task, mach_port_name_t name) {
    if (task == mach_task_self()) {
        uint64_t holder = darwin_process_current()->serial;
        pthread_mutex_lock(&task_ports_lock);
        for (task_port **link = &task_ports; *link != nullptr; link = &(*link)->next) {
            task_port *port = *link;
            if (port->name == name && port->holder == holder) {
                *link = port->next;
                free(port);
                break;
            }
        }
        pthread_mutex_unlock(&task_ports_lock);
    }
    return mach_port_deallocate(task, name);
}
DARWIN_SHIM(mach_port_deallocate)

static void time_value_from_ns(uint64_t ns, time_value_t *out) {
    out->seconds = (integer_t)(ns / 1000000000);
    out->microseconds = (integer_t)(ns % 1000000000 / 1000);
}

static int32_t host_base_priority(void) {
    policy_timeshare_base_data_t base;
    mach_msg_type_number_t count = POLICY_TIMESHARE_BASE_COUNT;
    if (task_info(mach_task_self(), TASK_SCHED_TIMESHARE_INFO, (task_info_t)&base, &count) != KERN_SUCCESS) {
        return 0;
    }
    return base.base_priority;
}

enum : task_flavor_t {
    // The flavor number user code on arm64 calls TASK_BASIC_INFO_64_2; XNU answers its original number with the
    // 32-bit layout.
    XNU_TASK_BASIC_INFO_64_NARROW = 5,
};

static kern_return_t emulated_task_info(uint64_t serial, task_flavor_t flavor, task_info_t out,
                                        mach_msg_type_number_t *count) {
    darwin_container *container = darwin_process_current()->container;
    pthread_mutex_lock(&container->lock);
    darwin_process *process = process_by_serial_locked(container, serial);
    darwin_task_usage usage;
    if (process == nullptr || !darwin_task_usage_locked(process, &usage)) {
        pthread_mutex_unlock(&container->lock);
        return KERN_INVALID_ARGUMENT;
    }
    pthread_mutex_unlock(&container->lock);
    uint64_t user = usage.exited.user + usage.live.user;
    uint64_t system = usage.exited.system + usage.live.system;
    switch (flavor) {
    case TASK_BASIC_INFO_32:
    case XNU_TASK_BASIC_INFO_64_NARROW: {
        if (*count < TASK_BASIC_INFO_32_COUNT) {
            return KERN_INVALID_ARGUMENT;
        }
        task_basic_info_32_t info = (task_basic_info_32_t)out;
        *info = (task_basic_info_32_data_t){
            .suspend_count = (integer_t)usage.suspend_count,
            .virtual_size = (natural_t)(usage.virtual_size > UINT32_MAX ? UINT32_MAX : usage.virtual_size),
            .resident_size = (natural_t)(usage.resident_size > UINT32_MAX ? UINT32_MAX : usage.resident_size),
            .policy = POLICY_TIMESHARE,
        };
        time_value_from_ns(user, &info->user_time);
        time_value_from_ns(system, &info->system_time);
        *count = TASK_BASIC_INFO_32_COUNT;
        return KERN_SUCCESS;
    }
    case TASK_BASIC_INFO_64_2: {
        if (*count < TASK_BASIC_INFO_64_2_COUNT) {
            return KERN_INVALID_ARGUMENT;
        }
        task_basic_info_64_2_t info = (task_basic_info_64_2_t)out;
        *info = (task_basic_info_64_2_data_t){
            .suspend_count = (integer_t)usage.suspend_count,
            .virtual_size = usage.virtual_size,
            .resident_size = usage.resident_size,
            .policy = POLICY_TIMESHARE,
        };
        time_value_from_ns(user, &info->user_time);
        time_value_from_ns(system, &info->system_time);
        *count = TASK_BASIC_INFO_64_2_COUNT;
        return KERN_SUCCESS;
    }
    case MACH_TASK_BASIC_INFO: {
        if (*count < MACH_TASK_BASIC_INFO_COUNT) {
            return KERN_INVALID_ARGUMENT;
        }
        mach_task_basic_info_t info = (mach_task_basic_info_t)out;
        *info = (mach_task_basic_info_data_t){
            .virtual_size = usage.virtual_size,
            .resident_size = usage.resident_size,
            .resident_size_max = usage.resident_size,
            .policy = POLICY_TIMESHARE,
            .suspend_count = (integer_t)usage.suspend_count,
        };
        time_value_from_ns(user, &info->user_time);
        time_value_from_ns(system, &info->system_time);
        *count = MACH_TASK_BASIC_INFO_COUNT;
        return KERN_SUCCESS;
    }
    case TASK_THREAD_TIMES_INFO: {
        if (*count < TASK_THREAD_TIMES_INFO_COUNT) {
            return KERN_INVALID_ARGUMENT;
        }
        task_thread_times_info_t info = (task_thread_times_info_t)out;
        time_value_from_ns(usage.live.user, &info->user_time);
        time_value_from_ns(usage.live.system, &info->system_time);
        *count = TASK_THREAD_TIMES_INFO_COUNT;
        return KERN_SUCCESS;
    }
    case TASK_SCHED_TIMESHARE_INFO: {
        if (*count < POLICY_TIMESHARE_BASE_COUNT) {
            return KERN_INVALID_ARGUMENT;
        }
        ((policy_timeshare_base_t)out)->base_priority = host_base_priority();
        *count = POLICY_TIMESHARE_BASE_COUNT;
        return KERN_SUCCESS;
    }
    case TASK_SCHED_RR_INFO:
    case TASK_SCHED_FIFO_INFO:
        return KERN_INVALID_POLICY;
    default:
        return KERN_INVALID_ARGUMENT;
    }
}

kern_return_t shim_task_info(task_name_t task, task_flavor_t flavor, task_info_t out, mach_msg_type_number_t *count) {
    uint64_t serial = task_port_target(task);
    if (serial == 0) {
        return task_info(task, flavor, out, count);
    }
    return emulated_task_info(serial, flavor, out, count);
}
DARWIN_SHIM(task_info)

typedef struct {
    thread_act_t *threads;
    mach_msg_type_number_t count;
    mach_msg_type_number_t capacity;
} thread_collect;

static bool collect_thread(void *context, thread_act_t thread) {
    thread_collect *collect = context;
    if (collect->count == collect->capacity) {
        collect->capacity = collect->capacity == 0 ? 16 : collect->capacity * 2;
        collect->threads = realloc(collect->threads, collect->capacity * sizeof(thread_act_t));
    }
    mach_port_t port;
    if (thread_get_special_port(thread, THREAD_READ_PORT, &port) == KERN_SUCCESS) {
        collect->threads[collect->count++] = port;
    }
    return true;
}

kern_return_t shim_task_threads(task_inspect_t task, thread_act_array_t *threads, mach_msg_type_number_t *count) {
    uint64_t serial = task_port_target(task);
    if (serial == 0) {
        return task_threads(task, threads, count);
    }
    darwin_container *container = darwin_process_current()->container;
    thread_collect collect = {};
    pthread_mutex_lock(&container->lock);
    darwin_process *process = process_by_serial_locked(container, serial);
    if (process == nullptr) {
        pthread_mutex_unlock(&container->lock);
        return KERN_INVALID_ARGUMENT;
    }
    darwin_task_threads_locked(process, collect_thread, &collect);
    pthread_mutex_unlock(&container->lock);
    vm_address_t array = 0;
    if (collect.count > 0 &&
        vm_allocate(mach_task_self(), &array, collect.count * sizeof(thread_act_t), VM_FLAGS_ANYWHERE) !=
            KERN_SUCCESS) {
        for (mach_msg_type_number_t index = 0; index < collect.count; ++index) {
            mach_port_deallocate(mach_task_self(), collect.threads[index]);
        }
        free(collect.threads);
        return KERN_RESOURCE_SHORTAGE;
    }
    if (collect.count > 0) {
        memcpy((void *)array, collect.threads, collect.count * sizeof(thread_act_t));
    }
    free(collect.threads);
    *threads = (thread_act_array_t)array;
    *count = collect.count;
    return KERN_SUCCESS;
}
DARWIN_SHIM(task_threads)

typedef struct {
    uintptr_t address;
    uintptr_t host;
    size_t size;
} task_range;

typedef struct {
    task_range *ranges;
    size_t count;
    size_t capacity;
} range_collect;

static void collect_range(void *context, uintptr_t address, uintptr_t host, size_t size) {
    range_collect *collect = context;
    if (host == 0 || size == 0) {
        return;
    }
    if (collect->count == collect->capacity) {
        collect->capacity = collect->capacity == 0 ? 16 : collect->capacity * 2;
        collect->ranges = realloc(collect->ranges, collect->capacity * sizeof(task_range));
    }
    collect->ranges[collect->count++] = (task_range){.address = address, .host = host, .size = size};
}

static int compare_ranges(const void *left, const void *right) {
    const task_range *a = left;
    const task_range *b = right;
    return a->address < b->address ? -1 : a->address > b->address;
}

// mach_vm_region and vm_region_64 are the same call for 64-bit tasks.
kern_return_t shim_mach_vm_region(vm_map_read_t task, mach_vm_address_t *address, mach_vm_size_t *size,
                                  vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t *count,
                                  mach_port_t *object_name) {
    uint64_t serial = task_port_target(task);
    if (serial == 0) {
        vm_address_t start = (vm_address_t)*address;
        vm_size_t length = 0;
        kern_return_t result = vm_region_64(task, &start, &length, flavor, info, count, object_name);
        if (result == KERN_SUCCESS) {
            *address = start;
            *size = length;
        }
        return result;
    }
    darwin_container *container = darwin_process_current()->container;
    range_collect collect = {};
    pthread_mutex_lock(&container->lock);
    darwin_process *process = process_by_serial_locked(container, serial);
    if (process == nullptr) {
        pthread_mutex_unlock(&container->lock);
        return KERN_INVALID_ARGUMENT;
    }
    darwin_task_ranges_locked(process, collect_range, &collect);
    pthread_mutex_unlock(&container->lock);
    qsort(collect.ranges, collect.count, sizeof(task_range), compare_ranges);
    kern_return_t result = KERN_INVALID_ADDRESS;
    for (size_t index = 0; index < collect.count; ++index) {
        const task_range *range = &collect.ranges[index];
        if (range->address + range->size <= *address) {
            continue;
        }
        uintptr_t offset = *address > range->address ? *address - range->address : 0;
        vm_address_t host = range->host + offset;
        vm_size_t host_size = 0;
        mach_msg_type_number_t host_count = *count;
        mach_port_t host_object = MACH_PORT_NULL;
        result = vm_region_64(mach_task_self(), &host, &host_size, flavor, info, &host_count, &host_object);
        if (result == KERN_INVALID_ADDRESS || (result == KERN_SUCCESS && host >= range->host + range->size)) {
            result = KERN_INVALID_ADDRESS;
            continue;
        }
        if (result != KERN_SUCCESS) {
            break;
        }
        if (host_object != MACH_PORT_NULL) {
            mach_port_deallocate(mach_task_self(), host_object);
        }
        mach_vm_address_t start = host < range->host ? range->host : host;
        mach_vm_address_t end = host + host_size;
        if (end > range->host + range->size) {
            end = range->host + range->size;
        }
        *address = range->address + (start - range->host);
        *size = end - start;
        *count = host_count;
        *object_name = MACH_PORT_NULL;
        break;
    }
    free(collect.ranges);
    return result;
}
DARWIN_SHIM(mach_vm_region)
