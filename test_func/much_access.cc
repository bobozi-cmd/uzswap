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
    size_t page_size = 4096;

    for (int i = 0; i < 5; i++)
    {
        // apply for memory
        void * ptmp = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        // memset
        memset(ptmp, 'A'+i, page_size);
        // release memory
        pt.push_back(ptmp);
        munmap(ptmp, page_size);
        // free(ptmp);
        // access memory
        printf("%c\n", ((char *)ptmp)[0]);
    }
    

}

int
main()
{
    much_access();

    exit(0);
}

