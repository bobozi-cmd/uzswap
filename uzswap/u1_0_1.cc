#include <iostream>
#include <vector>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include "u1.h"
using namespace std;

// ------------------------ udata
udata::udata()
{
    this->va_start = NULL;
    this->va_size = -1;
    this->ua_start = NULL;
    this->ua_size = -1;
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

// -------------------------------
int main()
{

    page_size = sysconf(_SC_PAGE_SIZE);
    // init uzswap
    close(open(UZSWAP, O_RDWR | O_CREAT | O_TRUNC , S_IRWXU | S_IRWXG | S_IRWXO));

    for (int i = 0; i < 3; i++)
    {
        size_t va_size = page_size;
        void* va_start = _malloc(1, va_size, NULL);
        if (va_start == NULL)
            exit(EXIT_FAILURE);
        
        // printf("new memory address is %p\n", va_start);
        
        udata tmp = udata();
        tmp.set_va(va_start, va_size);
        tmp.set_state(UDATA_NEW);
        udata_list.push_back(tmp);
    }

    // for (int i = 0; i < 10; i++)
    // {
    //     printf("%p\n", udata_list[i].get_va_start());
    // }
    
    // sleep(100);
    exit(0);
}

// interface
void* _malloc(size_t nelem, size_t elsize, struct uzswap_data (*compression_func)(long, size_t))
{
    void* ptr;

    ptr = calloc(nelem, elsize);
    if (ptr != NULL)
    {
        printf("[Stub] calloc %zuB address=%p\n", nelem*elsize, ptr);
        return ptr;
    }

    return NULL;
}
