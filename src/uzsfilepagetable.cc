#include "uzscommon.h"

void init_file_pagetable(uzs_file_pagetable *fpt)
{
    file_page *node = (file_page *)__libc_malloc(sizeof(file_page));
    init_file_page(node);

    fpt->headnode  = node;
    fpt->page_nums = 0;
}

void add_file_page(uzs_file_pagetable *fpt, file_page *fpg)
{
    if (fpt == NULL || fpg == NULL)
        handle_error("add_file_page: fpt == NULL || fpg == NULL");

    fpg->next = fpt->headnode->next;
    fpg->prior = fpt->headnode;

    fpt->headnode->next = fpg;
    if (fpg->next != NULL)
        fpg->next->prior = fpg;

    fpt->page_nums += 1;
}

/**
 * flush file_pages by entry.fp_data.first
*/
void flush_file_pages_by_pt(uzs_file_pagetable *fpt, file_page *first)
{
    if (fpt == NULL || first == NULL)
        handle_error("flush_file_pages_by_pt: fpt == NULL || first == NULL");

    file_page *next = first->same_va_next_page;
    while (next != NULL)
    {
        // flush current file_page
        update_file_page_data(first, NULL, 0, 0, UZSWAP_UNUSED);
        
        first->same_va_next_page = NULL;
        first = next;
        next = first->same_va_next_page;
    }

    if (first == NULL)
        handle_error("flush_file_pages_by_va: first == NULL");
    update_file_page_data(first, NULL, 0, 0, UZSWAP_UNUSED);

}

file_page *find_file_page_by_va(uzs_file_pagetable *fpt, void* target)
{
    if (fpt == NULL || target == NULL)
        handle_error("find_file_page_by_va: fpt == NULL || target == NULL");

    file_page *target_fpg;
    target_fpg = fpt->headnode->next;

    while(target_fpg != NULL)
    {
        if (target_fpg->data.va_start == target)
            break;
        target_fpg = target_fpg->next;
    }

    return target_fpg;
}

file_page *find_file_page_by_pt_va(uzs_file_pagetable *fpt, file_page *first, void* target)
{
    if (fpt == NULL || first == NULL || target == NULL)
        handle_error("find_file_page_by_pt: fpt == NULL || first == NULL || target == NULL");

    file_page *tfpg = first;
    while (tfpg != NULL)
    {
        if (tfpg->data.va_start == target)
            break;
        tfpg = tfpg->same_va_next_page;
    }

    return tfpg;
}

void show_file_pagetable(uzs_file_pagetable *fpt)
{
    fprintf(stderr, "FPT:----------------------------------\n");
    file_page *cur = fpt->headnode->next;
    fprintf(stderr, "\tva_start\t\tfile_Start\tfile_len  state\n");
    while (cur != NULL)
    {
        fprintf(stderr, "\t%p\t\t%10ld\t%5ld\t%5d\n", cur->data.va_start, cur->data.file_start, cur->data.file_len, cur->data.state);
        cur = cur->next;
    }
    fprintf(stderr, "+++++++++++++++++++++++++++++++++\n");

}