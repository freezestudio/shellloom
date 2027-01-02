/* shellloom — 模糊匹配（ASCII 大小写不敏感；参考 cpi 的 pi_fuzzy 算法，MIT）。 */
#ifndef SHELLLOOM_FUZZY_H
#define SHELLLOOM_FUZZY_H

#include <stddef.h>

typedef struct {
    int matches;
    double score;  /* 越小越好 */
} SlFuzzyMatch;

SlFuzzyMatch sl_fuzzy_match(const char *query, const char *text);
/* 按空白与 '/' 分词，每个词都必须模糊匹配；按总分之升序（稳定）返回原 item 指针数组。
 * 调用者释放 *out_items（元素仍归输入所有）。 */
size_t sl_fuzzy_filter(const void *items, size_t item_count, const char *query,
                       const char *(*get_text)(const void *item), const void ***out_items);

#endif
