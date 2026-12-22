#pragma once

#include "shared/common.h"

typedef struct {
    char product_name[64];
    char product_version[32];
    char build_version[32];
    char ios_support_version[32];
    uint32_t version;
    char kernel_release[32];
    char kernel_version[256];
    char machine[32];
    char model[32];
    char target_type[16];
    char target[32];
    uint32_t cryptex_chip;
    uint32_t cryptex_type;
    uint32_t cryptex_product_class;
} darwin_identity;

const darwin_identity *darwin_identity_current(void);
