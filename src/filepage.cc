#include "uzscommon.h"

void init_file_page(file_page *fpg)
{
    fpg->prior = NULL;
    fpg->next  = NULL;
    fpg->same_va_next_page = NULL;

    update_file_page_data(fpg, NULL, 0, 0, UZSWAP_UNUSED);

}

void update_file_page_data(file_page *fpg, void *vstart, size_t fstart, size_t flen, int state)
{
    fpg->data.va_start   = vstart;
    fpg->data.file_start = fstart;
    fpg->data.file_len   = flen;
    fpg->data.state      = state;
}