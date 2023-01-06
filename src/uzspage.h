#ifndef _UZSPAGE_H_
#define _UZSPAGE_H_

#define PAGE_UNUSED 0
#define PAGE_USING  1
#define PAGE_SWAP   2

typedef struct UZS_PAGE
{
    struct UZS_PAGE *next;
    void *addr;
    int state;
} uzs_page;


void init_page(uzs_page *pg);

#endif