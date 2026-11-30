/* runlimit SECONDS PROGRAM [ARGS]: runs it, and kills it after so long (a test must never block the boot). */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	int status = 0, limit = argc > 2 ? atoi(argv[1]) * 10 : 0;
	pid_t pid = argc > 2 ? fork() : -1;

	if (pid < 0) {
		return 2;
	}
	if (pid == 0) {
		execv(argv[2], argv + 2);
		_exit(127);
	}
	for (int i = 0; i < limit; i++) {
		if (waitpid(pid, &status, WNOHANG) == pid) {
			return 0;
		}
		usleep(100000);
	}
	printf("runlimit: %s killed after %s s\n", argv[2], argv[1]);
	kill(pid, SIGKILL);
	for (int i = 0; i < 50 && waitpid(pid, &status, WNOHANG) != pid; i++) {
		usleep(100000);
	}
	return 1;
}
