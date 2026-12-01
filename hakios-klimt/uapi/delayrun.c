/* delayrun SECONDS PROGRAM [ARGS]: waits, then becomes PROGRAM (a test that must run while the UI is up). */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	if (argc < 3) {
		return 2;
	}
	sleep((unsigned)atoi(argv[1]));
	execv(argv[2], argv + 2);
	perror("delayrun");
	return 127;
}
