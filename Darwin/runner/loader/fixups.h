#pragma once

#include "runner/loader/image.h"

bool darwin_fixups_apply(darwin_image *image, char **error_message);
// Collects what the images of the program interpose, which applies to everything they bind from then on.
bool darwin_interpose(char **error_message);
void darwin_class_fixups_apply(darwin_image *image);
void darwin_class_fixups_discard(darwin_image *image);
