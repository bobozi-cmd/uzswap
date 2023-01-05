#include "uzscommon.h"

void init_entry(uzs_entry *entry)
{
    entry->prior = NULL;
    entry->next  = NULL;
    entry->using_pages = 0;

    update_entry_data(entry, NULL, 0, 0);
    update_entry_fp_data(entry, NULL, 0);
}

void update_entry_data(uzs_entry *entry, void *vstart, size_t alloclen, size_t acutallen)
{
    entry->data.va_start    = vstart;
    entry->data.alloc_len   = alloclen;
    entry->data.actual_size = acutallen;
}

void update_entry_fp_data(uzs_entry *entry, file_page *first, size_t swapnums)
{
    entry->fp_data.first      = first;
    entry->fp_data.swap_nums  = swapnums;
}