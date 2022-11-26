// g++ -w -c u5_3_1.cc
// ar crv libu531.a u5_3_1.o
// g++ -w u5_3_1_test.cc libu531.a  -o u531test -lpthread -lz
// sudo ./u531test
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>

#include "u6_3_1.h"


uzswap sys;

int 
main()
{
    int n = 6;           // n virtual pages
    // sys.set_max_using_pages(3);
    void *start;     // Start of region handled by userfaultfd

    // 在uzswap里面注册要监控的虚拟内存范围
    start = sys.register_va(NULL, n);

    // 开启userfaultfd的监视
    sys.start_userfaultfd();

    // 使用n个page的空间，实际消耗内存是max_page_size
    int l;
    for (int i = 0; i < n; i++)
    {
        l = 0xf;
        while(l < sys.page_size()){
            char c = ((char *)start)[i*sys.page_size() + l];
            printf("Read address %p in main(): %c\n", start + i*sys.page_size() + l, c);

            l += 2048;
            usleep(100000);
        }            
        // sys.print_ua_mappings();
        // sys.print_va_pages();
    }

    sys.print_ua_mappings();
    sys.print_va_pages();

    for (int i = n-1; i >= 0; i--)
    {
        l = 0xf;
        while(l < sys.page_size()){
            char c = ((char *)start)[i*sys.page_size() + l];
            // printf("Read address %p in main(): %c\n", start + i*sys.page_size() + l, c);
            l += 2048;
            usleep(100000);
        }
    }

    sys.print_ua_mappings();
    sys.print_va_pages();

    exit(EXIT_SUCCESS);
}

