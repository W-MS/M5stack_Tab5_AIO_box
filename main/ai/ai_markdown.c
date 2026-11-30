#include "ai/ai_markdown.h"

#include <string.h>

static const char *line_end(const char *p, const char *end)
{
    while (p < end && *p != '\n') {
        p++;
    }
    return p;
}

static const char *trim_right(const char *start, const char *end)
{
    while (end > start && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    return end;
}

static const char *skip_line(const char *end, const char *file_end)
{
    if (end < file_end && *end == '\n') {
        return end + 1;
    }
    return end;
}

static bool is_blank_line(const char *start, const char *end)
{
    end = trim_right(start, end);
    return start == end;
}

static int heading_level(const char *start, const char *end, const char **text)
{
    int level = 0;
    const char *p = start;

    end = trim_right(start, end);
    while (p < end && *p == '#' && level < 7) {
        level++;
        p++;
    }
    if (level < 1 || level > 6 || p >= end) {
        return 0;
    }
    if (*p != ' ' && *p != '\t' && (unsigned char)*p < 0x80) {
        return 0;
    }
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    while (end > p && end[-1] == '#') {
        end--;
    }
    while (end > p && (end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    if (p >= end) {
        return 0;
    }
    if (text) {
        *text = p;
    }
    return level;
}

static bool is_fence(const char *start, const char *end)
{
    end = trim_right(start, end);
    while (start < end && (*start == ' ' || *start == '\t')) {
        start++;
    }
    return (size_t)(end - start) >= 3 && start[0] == '`' && start[1] == '`' && start[2] == '`';
}

static bool cell_is_rule(const char *start, const char *end)
{
    bool dash = false;

    while (start < end && (*start == ' ' || *start == '\t')) {
        start++;
    }
    while (end > start && (end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    if (start < end && *start == ':') {
        start++;
    }
    while (start < end && *start == '-') {
        dash = true;
        start++;
    }
    if (start < end && *start == ':') {
        start++;
    }
    return dash && start == end;
}

static int split_row(const char *start, const char *end, const char *cells[], const char *cell_ends[], int max_cols)
{
    int count = 0;

    end = trim_right(start, end);
    while (start < end && (*start == ' ' || *start == '\t')) {
        start++;
    }
    if (start < end && *start == '|') {
        start++;
    }
    while (start <= end && count < max_cols) {
        const char *cell = start;
        const char *cell_end = start;

        while (cell_end < end && *cell_end != '|') {
            cell_end++;
        }
        start = cell_end;
        while (cell < cell_end && (*cell == ' ' || *cell == '\t')) {
            cell++;
        }
        while (cell_end > cell && (cell_end[-1] == ' ' || cell_end[-1] == '\t')) {
            cell_end--;
        }
        if (start >= end && cell == cell_end && count > 0) {
            break;
        }
        cells[count] = cell;
        cell_ends[count] = cell_end;
        count++;
        if (start >= end) {
            break;
        }
        start++;
    }
    return count;
}

static bool is_separator(const char *start, const char *end)
{
    const char *cells[AI_MD_MAX_COLS];
    const char *cell_ends[AI_MD_MAX_COLS];
    int count;
    int i;

    if (!memchr(start, '|', (size_t)(trim_right(start, end) - start))) {
        return false;
    }
    count = split_row(start, end, cells, cell_ends, AI_MD_MAX_COLS);
    if (count <= 0) {
        return false;
    }
    for (i = 0; i < count; i++) {
        if (!cell_is_rule(cells[i], cell_ends[i])) {
            return false;
        }
    }
    return true;
}

static bool is_table_row(const char *start, const char *end)
{
    end = trim_right(start, end);
    return start < end && memchr(start, '|', (size_t)(end - start)) != NULL && !is_fence(start, end);
}

static const char *find_line(const char *block_start, const char *block_end, int index, const char **line_out)
{
    const char *p = block_start;
    int seen = 0;

    while (p < block_end) {
        const char *end = line_end(p, block_end);
        if (seen == index) {
            *line_out = end;
            return p;
        }
        seen++;
        p = skip_line(end, block_end);
    }
    return NULL;
}

int ai_markdown_parse(const char *text, ai_md_block_t *blocks, int max_blocks)
{
    const char *p;
    const char *end;
    int n = 0;

    if (!text || !blocks || max_blocks <= 0) {
        return 0;
    }
    p = text;
    end = text + strlen(text);
    while (p < end && n < max_blocks) {
        const char *next;
        const char *line_limit;

        while (p < end) {
            line_limit = line_end(p, end);
            if (!is_blank_line(p, line_limit)) {
                break;
            }
            p = skip_line(line_limit, end);
        }
        if (p >= end) {
            break;
        }
        if (n + 1 == max_blocks) {
            blocks[n].kind = AI_MD_PARAGRAPH;
            blocks[n].level = 0;
            blocks[n].rows = 0;
            blocks[n].cols = 0;
            blocks[n].start = p;
            blocks[n].end = end;
            return n + 1;
        }

        line_limit = line_end(p, end);
        if (is_fence(p, line_limit)) {
            const char *content = skip_line(line_limit, end);
            const char *cursor = content;
            const char *content_end = end;

            while (cursor < end) {
                const char *one = line_end(cursor, end);
                if (is_fence(cursor, one)) {
                    content_end = cursor;
                    cursor = skip_line(one, end);
                    break;
                }
                cursor = skip_line(one, end);
                content_end = cursor;
            }
            if (content < content_end && content_end[-1] == '\n') {
                content_end--;
                if (content_end > content && content_end[-1] == '\r') {
                    content_end--;
                }
            }
            if (content < content_end) {
                blocks[n].kind = AI_MD_CODE;
                blocks[n].level = 0;
                blocks[n].rows = 0;
                blocks[n].cols = 0;
                blocks[n].start = content;
                blocks[n].end = content_end;
                n++;
            }
            p = cursor;
            continue;
        }

        {
            const char *heading_text = NULL;
            int level = heading_level(p, line_limit, &heading_text);
            if (level > 0) {
                const char *heading_end = trim_right(heading_text, line_limit);
                while (heading_end > heading_text && heading_end[-1] == '#') {
                    heading_end--;
                }
                heading_end = trim_right(heading_text, heading_end);
                blocks[n].kind = AI_MD_HEADING;
                blocks[n].level = level;
                blocks[n].rows = 0;
                blocks[n].cols = 0;
                blocks[n].start = heading_text;
                blocks[n].end = heading_end;
                n++;
                p = skip_line(line_limit, end);
                continue;
            }
        }

        next = skip_line(line_limit, end);
        if (is_table_row(p, line_limit) && next < end && is_separator(next, line_end(next, end))) {
            const char *cursor = next;
            const char *sep_end = line_end(next, end);
            const char *header_cells[AI_MD_MAX_COLS];
            const char *header_ends[AI_MD_MAX_COLS];
            int cols;
            int rows = 1;

            cols = split_row(p, line_limit, header_cells, header_ends, AI_MD_MAX_COLS);
            cursor = skip_line(sep_end, end);
            while (cursor < end && rows < AI_MD_MAX_ROWS) {
                const char *one = line_end(cursor, end);
                if (!is_table_row(cursor, one) || is_separator(cursor, one)) {
                    break;
                }
                rows++;
                cursor = skip_line(one, end);
            }
            if (cols > 0) {
                blocks[n].kind = AI_MD_TABLE;
                blocks[n].level = 0;
                blocks[n].rows = rows;
                blocks[n].cols = cols;
                blocks[n].start = p;
                blocks[n].end = cursor;
                n++;
            }
            p = cursor;
            continue;
        }

        {
            const char *para = p;
            const char *para_end = line_limit;
            const char *cursor = next;

            while (cursor < end) {
                const char *one = line_end(cursor, end);
                const char *after = skip_line(one, end);
                if (is_blank_line(cursor, one) || is_fence(cursor, one) ||
                    heading_level(cursor, one, NULL) > 0 ||
                    (is_table_row(cursor, one) && after < end && is_separator(after, line_end(after, end)))) {
                    break;
                }
                para_end = one;
                cursor = after;
            }
            para_end = trim_right(para, para_end);
            if (para < para_end) {
                blocks[n].kind = AI_MD_PARAGRAPH;
                blocks[n].level = 0;
                blocks[n].rows = 0;
                blocks[n].cols = 0;
                blocks[n].start = para;
                blocks[n].end = para_end;
                n++;
            }
            p = cursor;
        }
    }
    return n;
}

bool ai_markdown_table_cell(const ai_md_block_t *block, int row, int col,
                            const char **cell_start, size_t *cell_len)
{
    const char *line = NULL;
    const char *line_end_ptr;
    const char *cells[AI_MD_MAX_COLS];
    const char *cell_ends[AI_MD_MAX_COLS];
    int index;
    int count;

    if (!block || block->kind != AI_MD_TABLE || !cell_start || !cell_len) {
        return false;
    }
    if (row < 0 || col < 0 || row >= block->rows || col >= block->cols) {
        return false;
    }
    index = row == 0 ? 0 : row + 1;
    line = find_line(block->start, block->end, index, &line_end_ptr);
    if (!line) {
        return false;
    }
    count = split_row(line, line_end_ptr, cells, cell_ends, AI_MD_MAX_COLS);
    if (col >= count) {
        *cell_start = line;
        *cell_len = 0;
        return true;
    }
    *cell_start = cells[col];
    *cell_len = (size_t)(cell_ends[col] - cells[col]);
    return true;
}

size_t ai_markdown_plain(const char *start, const char *end, char *dst, size_t dst_len)
{
    size_t out = 0;
    const char *p;

    if (!dst || dst_len == 0) {
        return 0;
    }
    dst[0] = '\0';
    if (!start) {
        return 0;
    }
    if (!end) {
        end = start + strlen(start);
    }
    p = start;
    while (p < end && out + 1 < dst_len) {
        if (p + 1 < end &&
            ((p[0] == '*' && p[1] == '*') || (p[0] == '_' && p[1] == '_'))) {
            char mark = p[0];
            const char *q = p + 2;
            const char *close = NULL;

            while (q + 1 < end && *q != '\n') {
                if (q[0] == mark && q[1] == mark) {
                    close = q;
                    break;
                }
                q++;
            }
            if (close && close > p + 2) {
                p += 2;
                while (p < close && out + 1 < dst_len) {
                    dst[out++] = *p++;
                }
                p = close + 2;
                continue;
            }
        }
        if (*p == '[') {
            const char *label = p + 1;
            const char *bracket = label;

            while (bracket < end && *bracket != '\n' && *bracket != ']') {
                bracket++;
            }
            if (bracket < end && *bracket == ']' && bracket + 1 < end && bracket[1] == '(' && bracket > label) {
                const char *url = bracket + 2;
                while (url < end && *url != '\n' && *url != ')') {
                    url++;
                }
                if (url < end && *url == ')') {
                    while (label < bracket && out + 1 < dst_len) {
                        dst[out++] = *label++;
                    }
                    p = url + 1;
                    continue;
                }
            }
        }
        dst[out++] = *p++;
    }
    dst[out] = '\0';
    return out;
}
