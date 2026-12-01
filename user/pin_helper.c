// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested;

static void handle_signal(int sig)
{
	(void)sig;
	stop_requested = 1;
}

static int write_str(const char *path, const char *str)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;
	size_t len = strlen(str);

	if (fd < 0)
		return -errno;
	n = write(fd, str, len);
	if (n < 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	close(fd);
	return (size_t)n == len ? 0 : -EIO;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s --size-mb <MB> [--proc-pin <path>] [--ready-file <path>]\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *proc_pin = "/proc/compact_dma_pin_bench/pin";
	const char *ready_file = NULL;
	size_t size_mb = 0;
	int opt;
	static const struct option long_opts[] = {
		{ "size-mb", required_argument, NULL, 's' },
		{ "proc-pin", required_argument, NULL, 'p' },
		{ "ready-file", required_argument, NULL, 'r' },
		{ NULL, 0, NULL, 0 }
	};

	while ((opt = getopt_long(argc, argv, "s:p:r:", long_opts, NULL)) != -1) {
		switch (opt) {
		case 's':
			size_mb = strtoull(optarg, NULL, 10);
			break;
		case 'p':
			proc_pin = optarg;
			break;
		case 'r':
			ready_file = optarg;
			break;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	if (size_mb == 0) {
		usage(argv[0]);
		return 1;
	}

	size_t len = size_mb * 1024UL * 1024UL;
	long page_size = sysconf(_SC_PAGESIZE);
	void *addr = mmap(NULL, len, PROT_READ | PROT_WRITE,
			  MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	if (addr == MAP_FAILED) {
		perror("mmap");
		return 1;
	}

	/*
	 * Ensure shmem pages are allocated as 4KB order-0 folios even when
	 * shmem THP is globally enabled.
	 */
	if (madvise(addr, len, MADV_NOHUGEPAGE) != 0 && errno != EINVAL) {
		perror("madvise(MADV_NOHUGEPAGE)");
		munmap(addr, len);
		return 1;
	}

	volatile unsigned char *p = (volatile unsigned char *)addr;

	for (size_t off = 0; off < len; off += (size_t)page_size)
		p[off] = (unsigned char)(((off >> 12) & 0xff) | 1);

	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handle_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	char cmd[128];
	int err;

	snprintf(cmd, sizeof(cmd), "pin %lx %zu\n", (unsigned long)addr, len);
	err = write_str(proc_pin, cmd);
	if (err != 0) {
		fprintf(stderr, "Failed to pin via %s: %s\n",
			proc_pin, strerror(-err));
		munmap(addr, len);
		return 1;
	}

	if (ready_file) {
		FILE *fp = fopen(ready_file, "w");

		if (!fp) {
			perror("fopen ready_file");
			write_str(proc_pin, "unpin\n");
			munmap(addr, len);
			return 1;
		}
		fprintf(fp, "%d %lx %zu\n", getpid(), (unsigned long)addr, len);
		fclose(fp);
	} else {
		printf("READY pid=%d addr=0x%lx len=%zu\n",
		       getpid(), (unsigned long)addr, len);
		fflush(stdout);
	}

	while (!stop_requested)
		pause();

	write_str(proc_pin, "unpin\n");
	munmap(addr, len);
	return 0;
}
