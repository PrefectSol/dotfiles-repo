#ifndef STATUS_H
#define STATUS_H

#include <stdbool.h>

#include "block.h"
#include "config.h"
#include "main.h"
#include "util.h"
#include "x11.h"

typedef struct {
#define ICON_LEN(icon, command, interval, signal) + (sizeof(icon) - 1)
#define STATUS_LENGTH                                                        \
    ((BLOCK_COUNT * ((MEMBER_LENGTH(block, output) - 1) + CLICKABLE_BLOCKS)) \
     BLOCKS(ICON_LEN) +                                                      \
     ((BLOCK_COUNT > 0 ? BLOCK_COUNT - 1 : 0) + LEADING_DELIMITER +          \
      TRAILING_DELIMITER) *                                                  \
         (LEN(DELIMITER) - 1) +                                              \
     1)
    char current[STATUS_LENGTH];
    char previous[STATUS_LENGTH];
#undef STATUS_LENGTH
#undef ICON_LEN

    const block* const blocks;
    const unsigned short block_count;
} status;

status status_new(const block* const blocks, const unsigned short block_count);
bool status_update(status* const status);
int status_write(const status* const status, const bool is_debug_mode,
                 x11_connection* const connection);

#endif  // STATUS_H
