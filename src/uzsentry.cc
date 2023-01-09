#include "uzscommon.h"

void init_entry(uzs_entry *entry)
{
    entry->prior = NULL;
    entry->next  = NULL;
    entry->using_pages = NULL;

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

void init_using_pages(uzs_entry *entry)
{
    if (entry == NULL)
        handle_error("init_using_pages: entry == NULL");

    void *addr = entry->data.va_start;
    if (addr == NULL)
        handle_error("init_using_pages: addr == NULL");
    
    long page_size = sysconf(_SC_PAGE_SIZE);

    uzs_page *new_pg = (uzs_page *)__libc_malloc(sizeof(uzs_page));
    init_page(new_pg);
    new_pg->addr = addr;
    addr = addr + page_size;
    
    entry->using_pages = new_pg;
    uzs_page *cur_pg = entry->using_pages;

    while(addr < entry->data.va_start + entry->data.actual_size)
    {
        uzs_page *new_pg = (uzs_page *)__libc_malloc(sizeof(uzs_page));
        init_page(new_pg);
        new_pg->addr = addr;
        addr = addr + page_size;

        cur_pg->next = new_pg;
        cur_pg = cur_pg->next;
    }
    // fprintf(stderr, "[--]init pages from %p to %p\n", entry->data.va_start, addr);
}

void free_using_pages(uzs_entry *entry)
{
    if (entry == NULL)
        handle_error("free_using_pages: entry == NULL");

    uzs_page *cur = entry->using_pages;
    while (cur != NULL)
    {
        entry->using_pages = cur->next;
        __libc_free(cur);
        cur = entry->using_pages;
    }

}

size_t check_using_pages(uzs_entry *entry)
{
    if (entry == NULL)
        handle_error("check_using_pages: entry == NULL");
    
    if (entry->using_pages == NULL)
        return 0;
    
    uzs_page *cur = entry->using_pages;
    size_t using_nums = 0;

    while (cur != NULL)
    {
        if (cur->state == PAGE_USING)
            using_nums += 1;
        cur = cur->next;
    }
    
    return using_nums;
}

uzs_page *find_page_by_va(uzs_entry *entry, void* target)
{
    if (entry == NULL || target == NULL)
        handle_error("find_page_by_va: entry == NULL || target == NULL");

    if (contains_va(entry->data.va_start, entry->data.actual_size, target) == -1)
        handle_error("find_page_by_va: contains_va(...) == -1");

    uzs_page *cur = entry->using_pages;
    while (cur != NULL)
    {
        if (cur->addr == target)
            break;
        cur = cur->next;
    }
    
    return cur;
}

void show_entry(uzs_entry *entry)
{
    fprintf(stderr, "ENTRY:-----------------------------------\n");
    fprintf(stderr, "va_start:%p, actual_size:%ld\n", entry->data.va_start, entry->data.actual_size);
    uzs_page *cur = entry->using_pages;
    fprintf(stderr, "addr\t\tstate\n");
    while (cur != NULL)
    {
        fprintf(stderr, "%p\t%d\n", cur->addr, cur->state);
        cur = cur->next;
    }
    fprintf(stderr, "+++++++++++++++++++++++++++++++++++++++++\n");
    
}