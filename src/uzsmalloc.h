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

/* ----------- Global Function Prototypes ------------------------ */
void uzs_malloc_init(const char *uzswap_path);
void uzs_malloc_cleanup();

void* uzs_malloc(size_t size);
void  uzs_free(void* ptr);
void* uzs_calloc(size_t nmemb, size_t size);
void* uzs_realloc(void *ptr, size_t size);