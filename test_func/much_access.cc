#include <iostream>
#include <vector>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>
using namespace std;

void
much_access()
{
    vector<void *> pt;
    size_t page_size = 40960;

    for (int i = 0; i < 5; i++)
    {
        int c;
        scanf("%d", &c);
        // apply for memory
        void * ptmp = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        
        // void* ptmp = malloc(page_size);

        // memset
        memset(ptmp, 'A'+i, page_size);
        // release memory
        pt.push_back(ptmp);
        
        scanf("%d", &c);
        munmap(ptmp, page_size);
        scanf("%d", &c);
        // free(ptmp);
        // access memory
        // printf("%c\n", ((char *)ptmp)[0]);
    }
    

}

int
main()
{
    much_access();

    exit(0);
}

