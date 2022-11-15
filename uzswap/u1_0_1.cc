#include <iostream>
#include <vector>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include "u1.h"
using namespace std;

// ------------------------ udata
udata::udata()
{
    this->va_start = NULL;
    this->va_size = 0;
    this->ua_start = NULL;
    this->ua_size = 0;
    this->state = UDATA_NEW;
}

udata::~udata()
{}

void udata::set_va(void* va_start, size_t va_size)
{
    this->va_start = va_start;
    this->va_size = va_size;
}

void udata::set_ua(void* ua_start, size_t ua_size)
{
    this->ua_start = ua_start;
    this->ua_size = ua_size;
}

void udata::set_state(int state)
{
    if (state < UDATA_NEW || state > UDATA_SWAP)
        exit(EXIT_FAILURE);

    this->state = state;
}

void* udata::get_va_start(){return this->va_start;}
void* udata::get_ua_start(){return this->ua_start;}
size_t udata::get_va_size(){return this->va_size;}
size_t udata::get_ua_size(){return this->ua_size;}
int udata::get_state(){return this->state;}


// ------------------------------ global variables
vector<udata> udata_list;
int page_size;
int max_used_page = 3;   // temp

// ------------------------------ temp func
void
random_write(void* va_start, size_t va_size);

int
check_used_page();

// -------------------------------
int main()
{

    page_size = sysconf(_SC_PAGE_SIZE);
    // init uzswap
    close(open(UZSWAP, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO));

    for (int i = 0; i < 4; i++)
    {
        size_t va_size = page_size;
        void* va_start = _malloc(1, va_size, NULL);
        if (va_start == NULL)
            exit(EXIT_FAILURE);
        
        udata tmp = udata();
        tmp.set_va(va_start, va_size);
        tmp.set_state(UDATA_NEW);
        udata_list.push_back(tmp);

        random_write(va_start, va_size);
    }

    // for(int i = 0; i < 4; i++)
    // {
    //     printf("address=%p, data=%c\n", udata_list[i].get_va_start(), ((char *)udata_list[i].get_va_start())[0]);
    // }

    exit(0);
}

// interface
void* _malloc(size_t nelem, size_t elsize, struct uzswap_data (*compression_func)(long, size_t))
{
    void* ptr;

    if (check_used_page() < 3)
    {
        ptr = calloc(nelem, elsize);
        if (ptr != NULL)
        {
            printf("[Stub] calloc %zuB address=%p\n", nelem*elsize, ptr);
            return ptr;
        }
    }
    printf("[Stub] No Memory!\n");
    if (nelem * elsize > page_size)
        return NULL;

    return NULL;
}



// ---------------------------------------
void
random_write(void* va_start, size_t va_size)
{
    // memset函数按字节对内存块进行初始化，
    // 所以不能用它将int数组初始化为0和-1之外的其他值（除非该值高字节和低字节相同）。
    char n;
    n = 'A' + rand()%10;

    printf("[Stub] set memory %p as %c\n", va_start, n);
    memset(va_start, n, va_size/sizeof(int) * sizeof(int));
}

int
check_used_page()
{
    // check number of used page
    int num_used_page = 0;
    for(int i=0; i < udata_list.size() ; i++)
    {
        if (udata_list[i].get_state() == UDATA_SWAP)
            continue;
        num_used_page++;
    }

    return num_used_page;
}
