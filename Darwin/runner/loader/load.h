#pragma once

#include "runner/loader/search.h"

int darwin_library_open_file(darwin_library_file *file, darwin_image **out, char **error_message);
int darwin_load_dependencies(darwin_image *image, darwin_load_chain *previous, char **error_message);
bool darwin_load_program(void);
// The images of DYLD_INSERT_LIBRARIES.
extern darwin_image_list darwin_inserted_images;
