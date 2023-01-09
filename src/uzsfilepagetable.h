#ifndef _UZSFILEPAGETABLE_H_
#define _UZSFILEPAGETABLE_H_

typedef struct UZS_FILE_PAGETABLE {
    file_page *headnode;
    size_t     page_nums;
} uzs_file_pagetable;

void init_file_pagetable(uzs_file_pagetable *fpt);
void add_file_page(uzs_file_pagetable *fpt, file_page *fpg);
void flush_file_pages_by_pt(uzs_file_pagetable *fpt, file_page *first);
file_page *find_file_page_by_va(uzs_file_pagetable *fpt, void* target);
file_page *find_file_page_by_pt_va(uzs_file_pagetable *fpt, file_page *first, void* target);
void show_file_pagetable(uzs_file_pagetable *fpt);

#endif