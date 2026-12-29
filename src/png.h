#pragma once
#include <stdbool.h>
#include "capture.h"

/* Save the whole picture, at full size. */
bool png_save(const char *path, const struct frame *f);
