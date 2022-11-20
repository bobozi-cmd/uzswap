// g++ -w -c u4_2_1.cc 
// ar crv libu4_2_1.a u4_2_1.o
// g++ -w u4_2_1_test.cc libu4_2_1.a  -o u4test

#include <stdlib.h>
#include <unistd.h>
#include <iostream>
#include <string.h>
#include <sys/mman.h>

#include "u4_2_1.h"

using namespace std;

// #ifndef TEST
//     #define TEST
// #endif

uzswap sys;

void
random_write(void *start, size_t size);

void
test_read_back_uzswap(void (*decompression_func)(struct udata *));

int main()
{
    void* va_start = sys._mmap(6 * sys.get_page_size(), NULL);
    
    if (va_start == MAP_FAILED)
        exit(EXIT_FAILURE);
    
    for (int i = 0; i < sys.use_list_size(); i++)
    {        
        random_write(sys.get_use_list()[i].get_va_start(), sys.get_page_size());
        printf("\n");
    }

    sys.print_lists();

    test_read_back_uzswap(NULL);

    sys.print_lists();
    
    exit(0);
}

void
random_write(void *start, size_t size)
{
    if (start == NULL || size <= 0)
        exit(EXIT_FAILURE);
    
    // memset函数按字节对内存块进行初始化，
    // 所以不能用它将int数组初始化为0和-1之外的其他值（除非该值高字节和低字节相同）。
    char n;
    n = 'A' + rand()%20;

#ifdef TEST
    printf("[Test] set memory %p as %c\n", start, n);
#endif
    memset(start, n, size);
}

void
test_read_back_uzswap(void (*decompression_func)(struct udata *))
{
    sys.print_mapping();
    sys.read_back_uzswap(sys.get_uzswap_list()[1].get_va_start() + 0xf, decompression_func);
    sys.print_mapping();

    for (int i = 0; i < 3; i++){
        size_t va_size = sys.get_page_size();
        void* va_start = sys._mmap(va_size, NULL);
        random_write(va_start, va_size);
    }
    sys.print_mapping();
    sys.read_back_uzswap(sys.get_uzswap_list()[0].get_va_start() + 0xf, decompression_func);
    sys.print_mapping();
}
