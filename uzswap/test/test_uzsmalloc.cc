// g++ ./test_uzsmalloc.cc -o test_uzsmalloc
// LD_PRELOAD=/home/zwb/Documents/Proj_uzswap/uzswap/uzswap/uzsmalloc/uzsmalloc.so ./test_uzsmalloc
#include <stdio.h>
#include <stdlib.h>

int
main(int argc, char **argv)
{
    void *ptr = malloc(4096);
    if (ptr != NULL){
		printf("You success! %p\n", ptr);
	} else {
		printf("???\n");
	} 
    free(ptr);

    exit(0);
}