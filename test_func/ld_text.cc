#include <stdio.h>
#include <string.h>
#include <stdlib.h>

int main(int argc, char **argv) {
	char passwd[] = "password";
	if (argc < 2) {
		printf("usage: %s <given-password>\n", argv[0]);
		return 0;
	}
	if (!strcmp(passwd, argv[1])) {
		printf("\033[0;32;32mPassword Correct!\n\033[m");
	} else {
        printf("\033[0;32;31mPassword Wrong!\n\033[m");
    }

	void * my_malloc = malloc(4096);
	if (my_malloc != NULL){
		printf("You success! %p\n", my_malloc);
	} else {
		printf("???\n");
	} 
	return 0;
}