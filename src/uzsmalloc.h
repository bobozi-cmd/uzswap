#include <stdlib.h>

#ifndef UZS_FALSE
    #define UZS_FALSE 0
#endif
#ifndef UZS_TRUE
    #define UZS_TRUE  1
#endif

#define handle_error(msg) \
    do { fprintf(stderr, msg); fprintf(stderr, "\n"); exit(EXIT_FAILURE); } while (0)

#ifndef UFFD_USER_MODE_ONLY
    #define UFFD_USER_MODE_ONLY 1
#endif

// UDATA_FLAG
#define UDATA_UNUSED 0
#define UDATA_USING  1
#define UDATA_SWAP   2

// FILE_ENTRY_FLAG
#define ENTRY_FREE   0
#define ENTRY_USING  1

/* ----------- Global Function Prototypes ------------------------ */
#if defined(__linux__)
/* ----------- Linux Wrapper Functions --------------------------- */
/* Extern declarations of glibc actual heap functions */
extern "C" void *__libc_malloc(size_t size);
extern "C" void __libc_free(void* ptr);
extern "C" void *__libc_calloc(size_t nmemb, size_t size);
extern "C" void *__libc_realloc(void* ptr, size_t size);
#endif


/**
 * every entry is a virtual memory page
 * va_start   : alloced page start address
 * page_addr  : actual page address
 * alloc_size : size user malloced for
 * pa_start   : page start address which is stored in uzswap
 * pa_size    : page compressed size
*/
typedef struct uzs_entry
{
    void *va_start = nullptr;
    size_t alloc_size = 0;
    void *sys_start = nullptr;
    size_t sys_size = 0;

    void *page_addr = nullptr;

    size_t pa_start = 0;
    size_t pa_size = 0;
    int state = UDATA_UNUSED;
}uzs_entry;

void uzs_malloc_init(char *path);
void uzs_malloc_cleanup();

void* uzs_malloc(size_t size);
void  uzs_free(void* ptr);
void* uzs_calloc(size_t nmemb, size_t size);
void* uzs_realloc(void *ptr, size_t size);

typedef struct file_entry
{
    void *page_addr;
    size_t pa_start;
    int state;
}file_entry;

/* ----------- Local Function Prototypes ------------------------ */
typedef struct uzs_list_node{
    uzs_entry *data;
    uzs_list_node *next;
}uzs_list_node;

typedef struct uzs_list{
    uzs_list_node *head=nullptr;
    size_t node_nums=0;
    // size_t using_pages=0;
}uzs_list;

uzs_list* uzs_list_init();
void uzs_insert(uzs_list *page_list, uzs_entry *data);
int uzs_delete_by_va(uzs_list *page_list, void* va_start);
uzs_entry *uzs_find_by_page_addr(const uzs_list *page_list, void* page_addr);
uzs_entry *uzs_find_by_va(const uzs_list *page_list, void* va_start);

void show_list(const uzs_list *page_list);
size_t check_using_pages(const uzs_list *page_list);