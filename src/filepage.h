#ifndef _FILEPAGE_H_
#define _FILEPAGE_H_

#define UZSWAP_UNUSED 0
#define UZSWAP_USING  1

typedef struct FILE_PAGE {
    struct FILE_PAGE *prior;
    struct FILE_PAGE *next;
    struct FILE_PAGE *same_va_next_page;

    struct {
        void  *va_start;
        size_t file_start;
        size_t file_len;
        int    state;
    } data;

} file_page;

void init_file_page(file_page *fpg);
void update_file_page_data(file_page *fpg, void *vstart, size_t fstart, size_t flen, int state);

#endif