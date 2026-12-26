#include "status.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "block.h"
#include "config.h"
#include "util.h"
#include "x11.h"

static bool has_status_changed(const status *const status) {
    return strcmp(status->current, status->previous) != 0;
}

status status_new(const block *const blocks,
                  const unsigned short block_count) {
    status status = {
        .current = {[0] = '\0'},
        .previous = {[0] = '\0'},

        .blocks = blocks,
        .block_count = block_count,
    };

    return status;
}

static void status_append(char *const dst, size_t *const len,
                          const size_t cap, const char *const src) {
    if (*len >= cap - 1) {
        return;
    }
    const size_t avail = cap - 1 - *len;
    const size_t n = strnlen(src, avail);
    (void)memcpy(dst + *len, src, n);
    *len += n;
    dst[*len] = '\0';
}

bool status_update(status *const status) {
    (void)strncpy(status->previous, status->current, LEN(status->current));
    status->previous[LEN(status->previous) - 1] = '\0';
    status->current[0] = '\0';
    size_t len = 0;
    const size_t cap = LEN(status->current);

    for (unsigned short i = 0; i < status->block_count; ++i) {
        const block *const block = &status->blocks[i];

        if (strlen(block->output) > 0) {
#if LEADING_DELIMITER
            status_append(status->current, &len, cap, DELIMITER);
#else
            if (len > 0) {
                status_append(status->current, &len, cap, DELIMITER);
            }
#endif

#if CLICKABLE_BLOCKS
            if (block->signal > 0) {
                const char signal[] = {(char)block->signal, '\0'};
                status_append(status->current, &len, cap, signal);
            }
#endif

            status_append(status->current, &len, cap, block->icon);
            status_append(status->current, &len, cap, block->output);
        }
    }

#if TRAILING_DELIMITER
    if (len > 0) {
        status_append(status->current, &len, cap, DELIMITER);
    }
#endif

    return has_status_changed(status);
}

int status_write(const status *const status, const bool is_debug_mode,
                 x11_connection *const connection) {
    if (is_debug_mode) {
        (void)printf("%s\n", status->current);
        return 0;
    }

    if (x11_set_root_name(connection, status->current) != 0) {
        return 1;
    }

    return 0;
}
