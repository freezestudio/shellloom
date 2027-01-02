/**
 * @file packages/tui/fuzzy.c
 * @brief Fuzzy matching utilities compatible with pi's packages/tui/src/fuzzy.ts.
 */

#include "fuzzy.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define bool int
#define true 1
#define false 0

/* Note: pi uses JS toLowerCase(); ASCII lowering is sufficient for the
 * identifiers/model names this matcher targets. Non-ASCII bytes pass through. */

static char *fuzzy_lower(const char *text) {
    if (text == NULL) {
        return NULL;
    }
    size_t len = strlen(text);
    char *lower = (char *)malloc(len + 1U);
    if (lower == NULL) {
        return NULL;
    }
    for (size_t i = 0U; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        lower[i] = (char)((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c);
    }
    lower[len] = '\0';
    return lower;
}

static bool is_boundary_char(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
           c == '\v' || c == '-' || c == '_' || c == '.' || c == '/' ||
           c == ':';
}

static double score_positions(const char *text_lower, const int *positions,
                              size_t num_positions) {
    double score = 0.0;
    int last = -1;
    int consecutive = 0;

    for (size_t k = 0U; k < num_positions; ++k) {
        int pos = positions[k];
        if (last == pos - 1) {
            consecutive++;
            score -= (double)consecutive * 5.0;
        } else {
            consecutive = 0;
            if (last >= 0 && pos > last + 1) {
                score += (double)(pos - last - 1) * 2.0;
            }
        }
        if (pos == 0 ||
            (pos > 0 && is_boundary_char((unsigned char)text_lower[pos - 1]))) {
            score -= 10.0;
        }
        if (pos >= 0) {
            score += (double)pos * 0.1;
        }
        last = pos;
    }
    return score;
}

/* Greedy alignment from start. Fills positions and returns false when a query
 * character is missing. positions must have room for strlen(query) entries. */
static bool align_from(const char *query, const char *text, int start,
                       int *positions) {
    size_t tlen = strlen(text);
    int next = start;
    size_t out = 0U;
    for (size_t q = 0U; query[q] != '\0'; ++q) {
        char needle = query[q];
        int found = -1;
        for (int i = next; i >= 0 && (size_t)i < tlen; ++i) {
            if (text[i] == needle) {
                found = i;
                break;
            }
        }
        if (found < 0) {
            return false;
        }
        positions[out++] = found;
        next = found + 1;
    }
    return true;
}

static size_t anchor_length(const char *query) {
    size_t qlen = strlen(query);
    if (qlen == 0U) {
        return 0U;
    }
    unsigned char first = (unsigned char)query[0];
    bool letters = first >= 'a' && first <= 'z';
    bool digits = first >= '0' && first <= '9';
    if (!letters && !digits) {
        return qlen;
    }
    size_t i = 1U;
    if (letters) {
        while (i < qlen && query[i] >= 'a' && query[i] <= 'z') {
            ++i;
        }
    } else {
        while (i < qlen && query[i] >= '0' && query[i] <= '9') {
            ++i;
        }
    }
    if (i < 2U) {
        return qlen;
    }
    /* The regex in pi is /^(?:[a-z]{2,}|[0-9]{2,})/; if the run reaches the
     * end of the query, the anchor is the whole query (same as fallback). */
    return i;
}

static size_t find_substring(const char *haystack, size_t hay_len, size_t from,
                             const char *needle, size_t needle_len) {
    if (needle_len == 0U || from > hay_len || needle_len > hay_len - from) {
        return (size_t)-1;
    }
    for (size_t i = from; i + needle_len <= hay_len; ++i) {
        if (memcmp(haystack + i, needle, needle_len) == 0) {
            return i;
        }
    }
    return (size_t)-1;
}

static SlFuzzyMatch match_query(const char *query, const char *text) {
    SlFuzzyMatch result = {false, 0.0};
    size_t qlen = strlen(query);
    size_t tlen = strlen(text);

    if (qlen == 0U) {
        result.matches = true;
        return result;
    }
    if (qlen > tlen) {
        return result;
    }

    int *positions = (int *)calloc(qlen, sizeof(int));
    if (positions == NULL) {
        return result;
    }

    if (!align_from(query, text, 0, positions)) {
        free(positions);
        return result;
    }

    double best = score_positions(text, positions, qlen);

    size_t anchor_len = anchor_length(query);
    size_t start = 0U;
    /* Search for the anchor starting strictly after positions[0], matching pi:
     * textLower.indexOf(anchor, positions[0] + 1). */
    size_t search_from = (size_t)positions[0] + 1U;
    while ((start = find_substring(text, tlen, search_from, query,
                                   anchor_len)) != (size_t)-1) {
        if (!align_from(query, text, (int)start, positions)) {
            break;
        }
        double score = score_positions(text, positions, qlen);
        if (score < best) {
            best = score;
        }
        search_from = start + 1U;
    }

    if (strcmp(query, text) == 0) {
        best -= 100.0;
    }
    free(positions);
    result.matches = true;
    result.score = best;
    return result;
}

SlFuzzyMatch sl_fuzzy_match(const char *query, const char *text) {
    SlFuzzyMatch no_match = {false, 0.0};
    if (query == NULL || text == NULL) {
        return no_match;
    }
    char *query_lower = fuzzy_lower(query);
    char *text_lower = fuzzy_lower(text);
    if (query_lower == NULL || text_lower == NULL) {
        free(query_lower);
        free(text_lower);
        return no_match;
    }

    size_t qlen = strlen(query_lower);
    SlFuzzyMatch primary = match_query(query_lower, text_lower);

    /* Try swapped alpha-numeric query: ^([a-z]+)([0-9]+)$ or
     * ^([0-9]+)([a-z]+)$. */
    size_t split = 0U;
    bool have_swap = false;
    if (qlen > 0U) {
        bool first_alpha = query_lower[0] >= 'a' && query_lower[0] <= 'z';
        bool first_digit = query_lower[0] >= '0' && query_lower[0] <= '9';
        if (first_alpha) {
            while (split < qlen && query_lower[split] >= 'a' &&
                   query_lower[split] <= 'z') {
                ++split;
            }
            if (split > 0U && split < qlen) {
                size_t j = split;
                while (j < qlen && query_lower[j] >= '0' &&
                       query_lower[j] <= '9') {
                    ++j;
                }
                have_swap = (j == qlen);
            }
        } else if (first_digit) {
            while (split < qlen && query_lower[split] >= '0' &&
                   query_lower[split] <= '9') {
                ++split;
            }
            if (split > 0U && split < qlen) {
                size_t j = split;
                while (j < qlen && query_lower[j] >= 'a' &&
                       query_lower[j] <= 'z') {
                    ++j;
                }
                have_swap = (j == qlen);
            }
        }
    }

    SlFuzzyMatch chosen = primary;
    if (have_swap) {
        /* Swapped = second run followed by first run. */
        char *swapped = (char *)malloc(qlen + 1U);
        if (swapped != NULL) {
            size_t first_len = split;
            size_t second_len = qlen - split;
            memcpy(swapped, query_lower + split, second_len);
            memcpy(swapped + second_len, query_lower, first_len);
            swapped[qlen] = '\0';
            SlFuzzyMatch swapped_match = match_query(swapped, text_lower);
            if (swapped_match.matches) {
                double swapped_score = swapped_match.score + 5.0;
                if (!(primary.matches && primary.score <= swapped_score)) {
                    chosen.matches = true;
                    chosen.score = swapped_score;
                }
            }
            free(swapped);
        }
    }

    free(query_lower);
    free(text_lower);
    return chosen;
}

static bool is_space_char(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
           c == '\v';
}

typedef struct {
    const void *item;
    double score;
} fuzzy_candidate_t;

static const void **all_items_copy(const void *items, size_t count) {
    if (count == 0U) {
        return NULL;
    }
    const void **result = (const void **)malloc(count * sizeof(*result));
    if (result == NULL) {
        return NULL;
    }
    const void *const *source = (const void *const *)items;
    for (size_t i = 0U; i < count; ++i) {
        result[i] = source[i];
    }
    return result;
}

size_t sl_fuzzy_filter(const void *items, size_t item_count,
                         const char *query,
                         const char *(*get_text)(const void *item),
                         const void ***out_items) {
    if (out_items != NULL) {
        *out_items = NULL;
    }
    if (items == NULL || query == NULL || get_text == NULL ||
        out_items == NULL) {
        return 0U;
    }
    if (item_count == 0U) {
        return 0U;
    }

    const char *start = query;
    while (*start != '\0' && is_space_char(*start)) {
        ++start;
    }
    if (*start == '\0') {
        const void **all = all_items_copy(items, item_count);
        if (all == NULL) {
            return 0U;
        }
        *out_items = all;
        return item_count;
    }

    size_t trimmed_len = strlen(start);
    while (trimmed_len > 0U && is_space_char(start[trimmed_len - 1U])) {
        --trimmed_len;
    }
    char *trimmed = (char *)malloc(trimmed_len + 1U);
    if (trimmed == NULL) {
        return 0U;
    }
    memcpy(trimmed, start, trimmed_len);
    trimmed[trimmed_len] = '\0';

    /* Split on runs of whitespace or '/'. */
    size_t token_cap = 8U;
    size_t token_count = 0U;
    char **tokens = (char **)malloc(token_cap * sizeof(*tokens));
    if (tokens == NULL) {
        free(trimmed);
        return 0U;
    }
    size_t pos = 0U;
    while (pos < trimmed_len) {
        while (pos < trimmed_len &&
               (is_space_char(trimmed[pos]) || trimmed[pos] == '/')) {
            ++pos;
        }
        if (pos >= trimmed_len) {
            break;
        }
        size_t begin = pos;
        while (pos < trimmed_len && !is_space_char(trimmed[pos]) &&
               trimmed[pos] != '/') {
            ++pos;
        }
        size_t len = pos - begin;
        if (token_count == token_cap) {
            size_t new_cap = token_cap * 2U;
            char **grown = (char **)realloc(tokens, new_cap * sizeof(*tokens));
            if (grown == NULL) {
                for (size_t t = 0U; t < token_count; ++t) {
                    free(tokens[t]);
                }
                free(tokens);
                free(trimmed);
                return 0U;
            }
            tokens = grown;
            token_cap = new_cap;
        }
        tokens[token_count] = (char *)malloc(len + 1U);
        if (tokens[token_count] == NULL) {
            for (size_t t = 0U; t < token_count; ++t) {
                free(tokens[t]);
            }
            free(tokens);
            free(trimmed);
            return 0U;
        }
        memcpy(tokens[token_count], trimmed + begin, len);
        tokens[token_count][len] = '\0';
        token_count++;
    }
    free(trimmed);

    if (token_count == 0U) {
        free(tokens);
        const void **all = all_items_copy(items, item_count);
        if (all == NULL) {
            return 0U;
        }
        *out_items = all;
        return item_count;
    }

    fuzzy_candidate_t *matches = (fuzzy_candidate_t *)malloc(
        item_count * sizeof(*matches));
    if (matches == NULL) {
        for (size_t t = 0U; t < token_count; ++t) {
            free(tokens[t]);
        }
        free(tokens);
        return 0U;
    }

    const void *const *source = (const void *const *)items;
    size_t match_count = 0U;
    for (size_t i = 0U; i < item_count; ++i) {
        const void *item = source[i];
        const char *text = get_text(item);
        if (text == NULL) {
            continue;
        }
        double total = 0.0;
        bool all_match = true;
        for (size_t t = 0U; t < token_count; ++t) {
            SlFuzzyMatch m = sl_fuzzy_match(tokens[t], text);
            if (!m.matches) {
                all_match = false;
                break;
            }
            total += m.score;
        }
        if (all_match) {
            matches[match_count].item = item;
            matches[match_count].score = total;
            match_count++;
        }
    }

    for (size_t t = 0U; t < token_count; ++t) {
        free(tokens[t]);
    }
    free(tokens);

    /* Stable insertion sort ascending by score (equal scores keep input order). */
    for (size_t i = 1U; i < match_count; ++i) {
        fuzzy_candidate_t key = matches[i];
        size_t j = i;
        while (j > 0U && matches[j - 1U].score > key.score) {
            matches[j] = matches[j - 1U];
            --j;
        }
        matches[j] = key;
    }

    if (match_count == 0U) {
        free(matches);
        return 0U;
    }

    const void **result = (const void **)malloc(match_count * sizeof(*result));
    if (result == NULL) {
        free(matches);
        return 0U;
    }
    for (size_t i = 0U; i < match_count; ++i) {
        result[i] = matches[i].item;
    }
    free(matches);
    *out_items = result;
    return match_count;
}
