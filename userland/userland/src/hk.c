/*
 * hk: the few commands a shell on the phone needs and the image has not (over ssh, sys/board/mtu3.c): one program, by its first word.
 *
 *   ls PATH...  cat FILE...  cp FROM TO  sysctl NAME[=VALUE]...  kill SIGNAL PID...  pid NAME...
 *   log [SECONDS]     the kernel's message buffer; with SECONDS, what is new in it for so long
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>

extern int proc_listallpids(void *buffer, int size);
extern int proc_name(int pid, void *buffer, uint32_t size);

static int
failed(const char *what)
{
	fprintf(stderr, "hk: %s: %s\n", what, strerror(errno));
	return 1;
}

static int
copy(int from, int to)
{
	static char piece[1 << 16];
	ssize_t n;

	while ((n = read(from, piece, sizeof(piece))) > 0) {
		if (write(to, piece, (size_t)n) != n) {
			return -1;
		}
	}
	return (int)n;
}

static void
list_one(const char *path, const char *name)
{
	struct stat st;

	if (lstat(path, &st) == 0) {
		printf("%06o %4u %4u %11lld %s\n", (unsigned)st.st_mode, st.st_uid, st.st_gid, (long long)st.st_size, name);
	}
}

static int
list(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *e;
	char full[2048];

	if (d == NULL) {
		list_one(path, path);
		return errno == ENOTDIR ? 0 : failed(path);
	}
	while ((e = readdir(d)) != NULL) {
		snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
		list_one(full, e->d_name);
	}
	closedir(d);
	return 0;
}

static int
one_sysctl(char *arg)
{
	char *value = strchr(arg, '=');
	uint8_t old[4096];
	size_t size = sizeof(old) - 1;

	if (value != NULL) {
		int v = atoi(value + 1);

		*value = 0;
		if (sysctlbyname(arg, NULL, NULL, &v, sizeof(v)) != 0) {
			return failed(arg);
		}
	}
	if (sysctlbyname(arg, old, &size, NULL, 0) != 0) {
		return failed(arg);
	}
	if (size == 4) {
		printf("%s: %d\n", arg, *(int *)(void *)old);
	} else if (size == 8) {
		printf("%s: %lld\n", arg, *(long long *)(void *)old);
	} else {
		old[size] = 0;
		printf("%s: %s\n", arg, (char *)old);
	}
	return 0;
}

static int
names(int argc, char **argv)
{
	static int pids[4096];
	int n = proc_listallpids(pids, sizeof(pids));
	char name[256];

	for (int i = 0; i < n; i++) {
		if (proc_name(pids[i], name, sizeof(name)) <= 0) {
			continue;
		}
		for (int k = 2; k < argc; k++) {
			if (strstr(name, argv[k]) != NULL) {
				printf("%d %s\n", pids[i], name);
			}
		}
	}
	return 0;
}

int
main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "";
	int wrong = 0;

	if (strcmp(what, "ls") == 0) {
		for (int i = 2; i < argc; i++) {
			wrong |= list(argv[i]);
		}
	} else if (strcmp(what, "cat") == 0) {
		for (int i = 2; i < argc; i++) {
			int fd = open(argv[i], O_RDONLY);

			wrong |= fd < 0 || copy(fd, 1) != 0 ? failed(argv[i]) : 0;
			close(fd);
		}
	} else if (strcmp(what, "cp") == 0 && argc == 4) {
		int from = open(argv[2], O_RDONLY), to = open(argv[3], O_WRONLY | O_CREAT | O_TRUNC, 0755);

		wrong = from < 0 || to < 0 || copy(from, to) != 0 ? failed(argv[3]) : 0;
	} else if (strcmp(what, "sysctl") == 0) {
		for (int i = 2; i < argc; i++) {
			wrong |= one_sysctl(argv[i]);
		}
	} else if (strcmp(what, "kill") == 0 && argc > 3) {
		for (int i = 3; i < argc; i++) {
			wrong |= kill(atoi(argv[i]), atoi(argv[2])) != 0 ? failed(argv[i]) : 0;
		}
	} else if (strcmp(what, "pid") == 0) {
		wrong = names(argc, argv);
	} else if (strcmp(what, "log") == 0) {
		static char all[8 << 20];
		size_t size = sizeof(all);

		if (sysctlbyname("kern.msgbuf", all, &size, NULL, 0) != 0) {
			return failed("kern.msgbuf");
		}
		fwrite(all, 1, size, stdout);
	} else {
		fprintf(stderr, "hk: ls, cat, cp, sysctl, kill, pid, log\n");
		return 64;
	}
	return wrong;
}
