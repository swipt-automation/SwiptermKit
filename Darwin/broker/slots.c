#include "broker/state.h"

#include "worker/launch.h"
#include "worker/layout.h"

#include <mach-o/loader.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool key_equal(const image_key *left, const image_key *right) {
    if (left->kind != right->kind) {
        return false;
    }
    if (left->kind == IMAGE_KEY_SHA256) {
        return memcmp(left->sha256, right->sha256, sizeof(left->sha256)) == 0;
    }
    return left->stat.dev == right->stat.dev && left->stat.ino == right->stat.ino &&
           left->stat.file_size == right->stat.file_size && left->stat.mtime_sec == right->stat.mtime_sec &&
           left->stat.mtime_nsec == right->stat.mtime_nsec && left->stat.ctime_sec == right->stat.ctime_sec &&
           left->stat.ctime_nsec == right->stat.ctime_nsec && left->stat.slice_offset == right->stat.slice_offset &&
           left->stat.slice_size == right->stat.slice_size;
}

static size_t hash_image_key(const image_key *key) {
    if (key->kind == IMAGE_KEY_SHA256) {
        uint64_t h0, h1;
        memcpy(&h0, key->sha256, sizeof(h0));
        memcpy(&h1, key->sha256 + 8, sizeof(h1));
        return broker_hash_u64(h0 ^ h1 ^ 1ULL);
    }
    uint64_t value = key->stat.dev ^ (key->stat.ino * 0x9e3779b97f4a7c15ULL) ^
                     ((uint64_t)key->stat.slice_offset << 1) ^ key->stat.slice_size ^
                     (uint64_t)key->stat.mtime_sec ^ (uint64_t)key->stat.mtime_nsec;
    return broker_hash_u64(value ^ 2ULL);
}

static void slot_key_grow(darwin_broker *broker) {
    size_t capacity = broker->slots_by_key_capacity ? broker->slots_by_key_capacity * 2 : 32;
    image_slot **entries = calloc(capacity, sizeof(*entries));
    size_t mask = capacity - 1;
    for (size_t index = 0; index < broker->slots_by_key_capacity; ++index) {
        image_slot *item = broker->slots_by_key[index];
        if (!item) {
            continue;
        }
        size_t slot = hash_image_key(&item->key) & mask;
        while (entries[slot]) {
            slot = (slot + 1) & mask;
        }
        entries[slot] = item;
    }
    free(broker->slots_by_key);
    broker->slots_by_key = entries;
    broker->slots_by_key_capacity = capacity;
}

static void slot_index_add(darwin_broker *broker, image_slot *item) {
    broker_map_put(&broker->slots_by_id, item->id, item);
    if ((broker->slots_by_key_count + 1) * 2 > broker->slots_by_key_capacity) {
        slot_key_grow(broker);
    }
    size_t mask = broker->slots_by_key_capacity - 1;
    size_t slot = hash_image_key(&item->key) & mask;
    while (broker->slots_by_key[slot]) {
        slot = (slot + 1) & mask;
    }
    broker->slots_by_key[slot] = item;
    ++broker->slots_by_key_count;
}

static void slot_index_remove(darwin_broker *broker, const image_slot *item) {
    broker_map_remove(&broker->slots_by_id, item->id);
    if (!broker->slots_by_key_capacity) {
        return;
    }
    size_t mask = broker->slots_by_key_capacity - 1;
    size_t index = hash_image_key(&item->key) & mask;
    while (broker->slots_by_key[index]) {
        if (broker->slots_by_key[index] == item) {
            size_t hole = index;
            for (size_t next = (hole + 1) & mask; broker->slots_by_key[next]; next = (next + 1) & mask) {
                const image_slot *entry = broker->slots_by_key[next];
                size_t ideal = hash_image_key(&entry->key) & mask;
                if (((next - ideal) & mask) >= ((next - hole) & mask)) {
                    broker->slots_by_key[hole] = broker->slots_by_key[next];
                    hole = next;
                }
            }
            broker->slots_by_key[hole] = nullptr;
            --broker->slots_by_key_count;
            return;
        }
        index = (index + 1) & mask;
    }
}

static image_slot *find_by_key(darwin_broker *broker, const image_key *key) {
    if (!broker->slots_by_key_capacity) {
        return nullptr;
    }
    size_t mask = broker->slots_by_key_capacity - 1;
    size_t index = hash_image_key(key) & mask;
    while (broker->slots_by_key[index]) {
        image_slot *item = broker->slots_by_key[index];
        if (key_equal(&item->key, key)) {
            return item;
        }
        index = (index + 1) & mask;
    }
    return nullptr;
}

static image_slot *find_by_id(darwin_broker *broker, uint64_t id) {
    return broker_map_get(&broker->slots_by_id, id);
}

static void worker_add_slot(worker *worker, image_slot *slot) {
    for (size_t index = 0; index < worker->slot_ref_count; ++index) {
        if (worker->slot_refs[index] == slot->id) {
            return;
        }
    }
    if (worker->slot_ref_count == worker->slot_ref_capacity) {
        size_t capacity = worker->slot_ref_capacity ? worker->slot_ref_capacity * 2 : 16;
        uint64_t *grown = realloc(worker->slot_refs, capacity * sizeof(*grown));
        if (!grown) {
            return;
        }
        worker->slot_refs = grown;
        worker->slot_ref_capacity = capacity;
    }
    worker->slot_refs[worker->slot_ref_count++] = slot->id;
    ++slot->ref_count;
}

static void reclaim_unused(darwin_broker *broker) {
    image_slot *item, *next;
    TAILQ_FOREACH_SAFE(item, &broker->image_slots, entry, next) {
        if (item->ref_count == 0) {
            slot_index_remove(broker, item);
            TAILQ_REMOVE(&broker->image_slots, item, entry);
            free(item);
        }
    }
}

static image_slot *allocate_slot(darwin_broker *broker, const image_key *key, uint64_t size, uint64_t limit) {
    uint64_t cursor = ARENA_IMAGE;
    image_slot *after = nullptr;
    image_slot *item;
    TAILQ_FOREACH(item, &broker->image_slots, entry) {
        if (item->base >= cursor && item->base - cursor >= size) {
            after = item;
            break;
        }
        uint64_t end = item->base + item->size;
        if (end > cursor) {
            cursor = end;
        }
    }
    if (!after && (limit <= cursor || limit - cursor < size)) {
        return nullptr;
    }
    if (after && (cursor > limit || limit - cursor < size)) {
        return nullptr;
    }
    image_slot *slot = calloc(1, sizeof(*slot));
    if (!slot) {
        return nullptr;
    }
    slot->id = ++broker->next_image_id;
    slot->base = cursor;
    slot->size = size;
    slot->key = *key;
    if (after) {
        TAILQ_INSERT_BEFORE(after, slot, entry);
    } else {
        TAILQ_INSERT_TAIL(&broker->image_slots, slot, entry);
    }
    slot_index_add(broker, slot);
    return slot;
}

static worker *pick_idle_victim(darwin_broker *broker, const worker *requester) {
    worker *victim = nullptr;
    uint64_t best_reclaimable = 0;
    uint64_t best_total = 0;
    worker *item;
    TAILQ_FOREACH(item, &broker->workers, entry) {
        if (item == requester || item->state != WORKER_IDLE || item->killed || item->slot_ref_count == 0) {
            continue;
        }
        uint64_t reclaimable = 0;
        uint64_t total = 0;
        for (size_t index = 0; index < item->slot_ref_count; ++index) {
            const image_slot *slot = find_by_id(broker, item->slot_refs[index]);
            if (!slot) {
                continue;
            }
            total += slot->size;
            if (slot->ref_count == 1) {
                reclaimable += slot->size;
            }
        }
        if (!victim || reclaimable > best_reclaimable || (reclaimable == best_reclaimable && total > best_total)) {
            victim = item;
            best_reclaimable = reclaimable;
            best_total = total;
        }
    }
    return victim;
}

uint64_t slots_macho_vmsize(int fd) {
    struct mach_header_64 header;
    if (pread(fd, &header, sizeof(header), 0) != (ssize_t)sizeof(header) || header.magic != MH_MAGIC_64 ||
        header.sizeofcmds == 0 || header.sizeofcmds > (1u << 20)) {
        return 0;
    }
    uint8_t *commands = malloc(header.sizeofcmds);
    if (!commands) {
        return 0;
    }
    uint64_t low = UINT64_MAX;
    uint64_t high = 0;
    if (pread(fd, commands, header.sizeofcmds, (off_t)sizeof(header)) == (ssize_t)header.sizeofcmds) {
        const uint8_t *cursor = commands;
        const uint8_t *end = commands + header.sizeofcmds;
        for (uint32_t index = 0; index < header.ncmds; ++index) {
            if ((size_t)(end - cursor) < sizeof(struct load_command)) {
                break;
            }
            const struct load_command *lc = (const void *)cursor;
            if (lc->cmdsize < sizeof(*lc) || lc->cmdsize > (size_t)(end - cursor)) {
                break;
            }
            if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
                const struct segment_command_64 *seg = (const void *)lc;
                if (seg->initprot != 0 && seg->vmsize != 0 && seg->vmaddr <= UINT64_MAX - seg->vmsize) {
                    if (seg->vmaddr < low) {
                        low = seg->vmaddr;
                    }
                    if (seg->vmaddr + seg->vmsize > high) {
                        high = seg->vmaddr + seg->vmsize;
                    }
                }
            }
            cursor += lc->cmdsize;
        }
    }
    free(commands);
    return high > low ? DARWIN_PAGE_ROUND(high - low) : 0;
}

bool slots_cached_vmsize(darwin_broker *broker, const image_key *key, uint64_t *vmsize_out) {
    const image_slot *existing = find_by_key(broker, key);
    if (!existing || !existing->has_signed_vmsize) {
        return false;
    }
    *vmsize_out = existing->signed_vmsize;
    return true;
}

void slots_set_signed_vmsize(darwin_broker *broker, uint64_t id, uint64_t signed_vmsize) {
    image_slot *slot = find_by_id(broker, id);
    if (slot) {
        slot->signed_vmsize = signed_vmsize;
        slot->has_signed_vmsize = true;
    }
}

void slots_acquire(darwin_broker *broker, worker *requester, const image_key *key, uint64_t size, uint64_t *id_out,
                   uint64_t *base_out, uint64_t *size_out) {
    *id_out = 0;
    *base_out = 0;
    *size_out = 0;
    uint64_t aligned = DARWIN_PAGE_ROUND(size);
    if (!size || aligned < size) {
        return;
    }
    uint64_t limit = arena_data_base(requester->identity.arena_size);
    image_slot *existing = find_by_key(broker, key);
    if (existing) {
        if (existing->size >= aligned && existing->base + existing->size <= limit) {
            worker_add_slot(requester, existing);
            *id_out = existing->id;
            *base_out = existing->base;
            *size_out = existing->size;
            return;
        }
        if (existing->ref_count > 0) {
            return;
        }
        slot_index_remove(broker, existing);
        TAILQ_REMOVE(&broker->image_slots, existing, entry);
        free(existing);
    }
    image_slot *slot = allocate_slot(broker, key, aligned, limit);
    if (!slot) {
        reclaim_unused(broker);
        slot = allocate_slot(broker, key, aligned, limit);
    }
    while (!slot) {
        worker *victim = pick_idle_victim(broker, requester);
        if (!victim) {
            break;
        }
        worker_kill(broker, victim);
        slots_worker_drop(broker, victim);
        broker_wake(broker);
        reclaim_unused(broker);
        slot = allocate_slot(broker, key, aligned, limit);
    }
    if (!slot) {
        return;
    }
    worker_add_slot(requester, slot);
    *id_out = slot->id;
    *base_out = slot->base;
    *size_out = slot->size;
}

void slots_claim_fork(darwin_broker *broker, claim *claim, const void *data, size_t size) {
    if (size < sizeof(launch_fork)) {
        return;
    }
    launch_fork launch;
    memcpy(&launch, data, sizeof(launch));
    if (launch.magic != LAUNCH_FORK_MAGIC) {
        return;
    }
    size_t fds_size = 0;
    size_t regions_size = 0;
    size_t total = 0;
    if (__builtin_mul_overflow((size_t)launch.state.fd_count, sizeof(launch_fd), &fds_size) ||
        __builtin_mul_overflow((size_t)launch.region_count, sizeof(fork_region), &regions_size) ||
        __builtin_add_overflow(sizeof(launch), fds_size, &total) ||
        __builtin_add_overflow(total, regions_size, &total) || total != size) {
        return;
    }
    const uint8_t *regions_base = (const uint8_t *)data + sizeof(launch) + fds_size;
    size_t capacity = 0;
    for (uint32_t index = 0; index < launch.region_count; ++index) {
        fork_region region;
        memcpy(&region, regions_base + (size_t)index * sizeof(region), sizeof(region));
        if (region.kind != FORK_REGION_CODE || region.image_id == 0) {
            continue;
        }
        bool seen = false;
        for (size_t ref = 0; ref < claim->slot_ref_count; ++ref) {
            if (claim->slot_refs[ref] == region.image_id) {
                seen = true;
                break;
            }
        }
        if (seen) {
            continue;
        }
        image_slot *slot = find_by_id(broker, region.image_id);
        if (!slot) {
            continue;
        }
        if (claim->slot_ref_count == capacity) {
            size_t next = capacity ? capacity * 2 : 16;
            uint64_t *grown = realloc(claim->slot_refs, next * sizeof(*grown));
            if (!grown) {
                return;
            }
            claim->slot_refs = grown;
            capacity = next;
        }
        claim->slot_refs[claim->slot_ref_count++] = slot->id;
        ++slot->ref_count;
    }
}

void slots_transfer_claim(darwin_broker *broker, claim *claim, worker *worker) {
    for (size_t index = 0; index < claim->slot_ref_count; ++index) {
        image_slot *slot = find_by_id(broker, claim->slot_refs[index]);
        if (slot) {
            worker_add_slot(worker, slot);
        }
    }
}

void slots_claim_release(darwin_broker *broker, claim *claim) {
    for (size_t index = 0; index < claim->slot_ref_count; ++index) {
        image_slot *slot = find_by_id(broker, claim->slot_refs[index]);
        if (slot && slot->ref_count > 0) {
            --slot->ref_count;
        }
    }
    free(claim->slot_refs);
    claim->slot_refs = nullptr;
    claim->slot_ref_count = 0;
}

void slots_worker_drop(darwin_broker *broker, worker *worker) {
    for (size_t index = 0; index < worker->slot_ref_count; ++index) {
        image_slot *slot = find_by_id(broker, worker->slot_refs[index]);
        if (slot && slot->ref_count > 0) {
            --slot->ref_count;
        }
    }
    free(worker->slot_refs);
    worker->slot_refs = nullptr;
    worker->slot_ref_count = 0;
    worker->slot_ref_capacity = 0;
}

void slots_destroy(darwin_broker *broker) {
    image_slot *item;
    while ((item = TAILQ_FIRST(&broker->image_slots))) {
        TAILQ_REMOVE(&broker->image_slots, item, entry);
        free(item);
    }
    broker_map_free(&broker->slots_by_id);
    free(broker->slots_by_key);
    broker->slots_by_key = nullptr;
    broker->slots_by_key_count = 0;
    broker->slots_by_key_capacity = 0;
}
