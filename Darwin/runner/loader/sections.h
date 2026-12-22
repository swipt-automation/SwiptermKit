#pragma once

#include "runner/loader/image.h"

void darwin_unwind_init(void);
void darwin_sections_prepare(darwin_image *image);

void darwin_tlv_get_addr(void);
