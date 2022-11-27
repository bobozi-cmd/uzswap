#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
	char passwd[] = "password";
	if (argc < 2) {
		printf("usage: %s <given-password>\n", argv[0]);
		return 0;
	}
	if (!strcmp(passwd, argv[1])) {
		printf("\033[0;32;32mPassword Correct!\n\033[m");
		return 1;
	} else {
        printf("\033[0;32;31mPassword Wrong!\n\033[m");
        return 0;
    }
}