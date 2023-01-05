#ifndef _UZSPAGETABLE_H_
#define _UZSPAGETABLE_H_

typedef struct UZS_PAGETABLE
{
    uzs_entry  *headnode;
    size_t      entry_nums;
    size_t      all_using_pages;
} uzs_pagetable;

void init_pagetable(uzs_pagetable *pt);
void insert_entry(uzs_pagetable *pt, uzs_entry *entry);
file_page *delete_entry_by_va(uzs_pagetable *pt, void *target);
uzs_entry *find_entry_by_va(uzs_pagetable *pt, void *target);
void show_pagetable(uzs_pagetable *pt);
uzs_entry *find_entry_contain_va(uzs_pagetable *pt, void *target);

static inline int contains_va(void *vstart, size_t len, void *target);

#endif