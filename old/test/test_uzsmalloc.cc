#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
main(int argc, char **argv)
{
	int n = 100;  // total pages = n(n-1)/2
    void *ptr[n];

	for (int i = 1; i <= n; i++)
	{
		ptr[i-1] = malloc(4096*i);
	}

	for (int i = 1; i <= n; i++)
	{
		int l = 0xf;
		printf("=============%d=========\n", i);
        while(l < 4096*i){
            char c = ((char *)ptr[i-1])[l];
            // printf("Read address %p in main(): %c\n", ptr[i-1] + (i-1)*4096 + l, c);
            l += 2048;
        }
	}

	for (int i = 1; i <= n; i++)
	{
		free(ptr[i-1]);
	}

    exit(0);
}