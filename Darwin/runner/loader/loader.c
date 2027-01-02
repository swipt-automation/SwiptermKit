#include "runner/loader/loader.h"

#include "runner/loader/dyld_process.h"
#include "runner/loader/link.h"
#include "runner/loader/load.h"
#include "runner/loader/objc.h"
#include "runner/loader/sections.h"
#include "runner/loader/symbols.h"
#include "runner/process/process.h"
#include "runner/services/control.h"
#include "shared/allocation.h"
#include "shared/log.h"

#include <stdlib.h>

int darwin_loader_run(int argc, char **argv, char **envp) {
    if (darwin_symbols_init() != 0 || darwin_signal_init() != 0) {
        darwin_log("dyld: cannot initialize loader\n");
        return 126;
    }
    darwin_unwind_init();
    darwin_objc_init();
    if (!darwin_load_program()) {
        darwin_control_sign_close();
        return 126;
    }
    darwin_control_sign_close();
    char **apple = envp;
    while (*apple++ != nullptr) {}
    if (!darwin_link_init(apple)) {
        darwin_log("dyld: libobjc lacks _objc_map_images or _objc_load_image\n");
        return 126;
    }
    char *message = nullptr;
    if (darwin_link_images(0, &message) != 0) {
        darwin_log("dyld: %s\n", message);
        process_free(message);
        return 126;
    }
    darwin_initialize_program();
    darwin_dyld_main();
    int (*entry)(int, char **, char **, char **) = (void *)(darwin_main_image->base + darwin_main_image->entry_offset);
    return entry(argc, argv, envp, apple);
}
