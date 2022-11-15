#include <stdlib.h>
#include <stdio.h>


int 
main()
{
    int n;
    for (int i = 0; i <= 10 ; i++){
        n = rand()%10;
        printf("%d\n", n);
    }
    exit(0);
}

