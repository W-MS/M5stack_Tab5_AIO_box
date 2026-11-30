#pragma once

#include <stddef.h>
#include <stdbool.h>

typedef enum {
    AI_MD_PARAGRAPH = 0,
    AI_MD_HEADING = 1,
    AI_MD_CODE = 2,
    AI_MD_TABLE = 3,
} ai_md_kind_t;

typedef struct {
    ai_md_kind_t kind;
    int level;
    int rows;
    int cols;
    const char *start;
    const char *end;
} ai_md_block_t;

#define AI_MD_MAX_COLS 6
#define AI_MD_MAX_ROWS 16

int ai_markdown_parse(const char *text, ai_md_block_t *blocks, int max_blocks);

bool ai_markdown_table_cell(const ai_md_block_t *block, int row, int col,
                            const char **cell_start, size_t *cell_len);

size_t ai_markdown_plain(const char *start, const char *end, char *dst, size_t dst_len);
