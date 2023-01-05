#ifndef _UZSENTRY_H_
#define _UZSENTRY_H_

typedef struct UZS_ENTRY {

    struct UZS_ENTRY *prior;
    struct UZS_ENTRY *next;
    size_t using_pages;

    // actual_size >= alloc_len
    struct {
        void *va_start;
        size_t alloc_len;
        size_t actual_size;
    } data;

    struct {
        file_page *first;
        size_t     swap_nums;
    } fp_data;

} uzs_entry;

void init_entry(uzs_entry *entry);
void update_entry_data(uzs_entry *entry, void *vstart, size_t alloclen, size_t acutallen);
void update_entry_fp_data(uzs_entry *entry, file_page *first, size_t swapnums);

#endif