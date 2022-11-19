// g++ -w -c u3_2_1.cc 
// ar crv libu3_2_1.a u3_2_1.o
// g++ -w u3_2_1_test.cc libu3_2_1.a  -o u3test

#include "u3_2_1.h"
#include <stdlib.h>
#include <unistd.h>
#include <iostream>
#include <string.h>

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
    for (int i = 0; i < 6; i++)
    {
        size_t va_size = sys.get_page_size();
        void* va_start = sys._mmap(va_size, NULL);
        if (va_start == NULL)
            exit(EXIT_FAILURE);
        
        random_write(va_start, va_size);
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
