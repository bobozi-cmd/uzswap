#include "uzscommon.h"

void init_page(uzs_page *pg)
{
    if (pg == NULL)
        handle_error("init_page: pg == NULL");
    
    pg->next = NULL;
    pg->addr = NULL;
    pg->state = PAGE_UNUSED; 
}
