#include "darwin_worker.h"

#include <pthread.h>
#include <signal.h>
#include <sys/event.h>
#include <unistd.h>

int mach_ports_lookup(task_t task, mach_port_array_t *ports, mach_msg_type_number_t *count);

static void *follow_host(void *queue) {
    struct kevent event;
    kevent((int)(intptr_t)queue, nullptr, 0, &event, 1, nullptr);
    _exit(1);
}

int main(void) {
    mach_port_t *ports;
    mach_msg_type_number_t count;
    if (mach_ports_lookup(mach_task_self(), &ports, &count) != KERN_SUCCESS || !count) {
        return 1;
    }
    // The system ends an extension with its host, but not a child process.
    int queue = kqueue();
    struct kevent event;
    EV_SET(&event, getppid(), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
    kevent(queue, &event, 1, nullptr, 0, nullptr);
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_t thread;
    pthread_create(&thread, nullptr, follow_host, (void *)(intptr_t)queue);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    darwin_worker_run(ports[0]);
}
