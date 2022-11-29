#include <stdio.h>
#include <stdlib.h>

int
main(int argc, char **argv)
{
    void *ptr = malloc(4096);
    void *ptr2 = malloc(4096*2);
    if (ptr != NULL){
		printf("You success! %p\n", ptr);
	} else {
		printf("???\n");
	} 

    if (ptr2 != NULL){
		printf("You success2! %p\n", ptr2);
	} else {
		printf("???2\n");
	}

	free(ptr);
	free(ptr2);

    exit(0);
}