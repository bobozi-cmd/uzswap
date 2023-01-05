#include "uzscommon.h"

void init_pagetable(uzs_pagetable *pt)
{
    uzs_entry *head = (uzs_entry *)__libc_malloc(sizeof(uzs_entry));
    init_entry(head);

    pt->headnode   = head;
    pt->entry_nums = 0;
    pt->all_using_pages = 0;
}

/**
 * 头插法
 * before: pt->head<->elem1<->elem2->null
 * after : pt->head<->entry<->elem1<->elem2->null
*/
void insert_entry(uzs_pagetable *pt, uzs_entry *entry)
{
    if (pt == NULL || entry == NULL)
        handle_error("insert_entry: pt == NULL || entry == NULL");

    // 1.  pt->head<-entry->elem1<->elem2->null
    // E1. pt->head<-entry->null
    entry->next = pt->headnode->next;
    entry->prior = pt->headnode;

    // 2.  pt->head<->entry<->elem1<->elem2->null
    // E2. pt->head<->entry->null
    pt->headnode->next = entry;
    if (entry->next != NULL)
        entry->next->prior = entry;

    // 3. count
    pt->entry_nums += 1;
    pt->all_using_pages += entry->using_pages;
}

/**
 * 通过uzs_entry.data.va_start进行entry的定位和删除，并返回fp_data.first
 * before: pt->head<->elem1<->target<->elem3->null
 * after : pt->head<->elem1<->elem3->null
*/
file_page *delete_entry_by_va(uzs_pagetable *pt, void *target)
{
    if (pt == NULL || target == NULL)
        handle_error("delete_entry_by_va: pt == NULL || target == NULL");

    uzs_entry *target_entry;
    file_page *first;
    target_entry = pt->headnode->next;
    // 1. locate target_entry
    while (target_entry != NULL)
    {
        if (target_entry->data.va_start == target)
            break;
        target_entry = target_entry->next;
    }
    // 2. ensure whether target_entry exists
    if (target_entry == NULL)
        return NULL;
    // 3. delete target_entry
    target_entry->prior->next = target_entry->next;
    if (target_entry->next != NULL)
        target_entry->next->prior = target_entry->prior;
    first = target_entry->fp_data.first;
    // 4. count
    pt->entry_nums -= 1;
    pt->all_using_pages -= target_entry->using_pages;

    // 5. free target_entry
    __libc_free(target_entry);
    
    return first;
}

/**
 * return target_entry or NULL
*/
uzs_entry *find_entry_by_va(uzs_pagetable *pt, void *target)
{
    if (pt == NULL || target == NULL)
        handle_error("find_entry_by_va: pt == NULL || target == NULL");

    uzs_entry *target_entry;
    target_entry = pt->headnode->next;

    while(target_entry != NULL)
    {
        if (target_entry->data.va_start == target)
            break;
        target_entry = target_entry->next;
    }

    return target_entry;
}


uzs_entry *find_entry_contain_va(uzs_pagetable *pt, void *target)
{
    if (pt == NULL || target == NULL)
        handle_error("find_entry_by_va: pt == NULL || target == NULL");

    uzs_entry *target_entry;
    target_entry = pt->headnode->next;

    while(target_entry != NULL)
    {
        if (contains_va(target_entry->data.va_start, target_entry->data.actual_size, target) == 0)
            break;
        target_entry = target_entry->next;
    }

    return target_entry;
}

void show_pagetable(uzs_pagetable *pt)
{
    fprintf(stderr, "PT:------------------------------\n");
    int idx = 0;
    uzs_entry *cur = pt->headnode->next;
    fprintf(stderr, "\tva_start\t\t alloc_len\n");
    while (cur != NULL)
    {
        fprintf(stderr, "\t%p\t\t%10ld\n", cur->data.va_start, cur->data.alloc_len);
        cur = cur->next;
    }
    
    fprintf(stderr, "+++++++++++++++++++++++++++++++++\n");

}

static inline int contains_va(void *vstart, size_t len, void *target)
{
    if (vstart <= target && target < vstart + len)
        return 0;
    return -1;
}