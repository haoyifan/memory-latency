#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>      // for O_RDWR, O_CREAT
#include <sys/mman.h>   // for mmap, munmap
#include <sys/stat.h>   // for ftruncate, file modes
#include <unistd.h>     // for close, ftruncate
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <stdint.h>

#define DEFAULT_ACCESSES 10000000
#define WARMUP_ACCESSES 10000000
#define DEFAULT_STRIDE 512
#define DEFAULT_CACHE_LINE_SIZE 64
#define MIN_SIZE 512
#define DEFAULT_MAX_SIZE (1024 * 1024 * 1024)

/* Spin-polling synchronization variable for concurrent tests */
static volatile int ready[2];
static unsigned opt_line_sz = DEFAULT_CACHE_LINE_SIZE;
static unsigned long opt_accesses = DEFAULT_ACCESSES;
static unsigned opt_stride = DEFAULT_STRIDE;
static unsigned long opt_max_size = DEFAULT_MAX_SIZE;
static int opt_forward = 0;
static int opt_index_based = 0;
static int opt_concurrent = 0;
static int opt_huge_pages = 0;
static int opt_use_pmc = 0;
int fd_tlb;
int fd_ins;
static struct option long_options[] = {
	{"line-size", optional_argument, 0, 'l'},
	{"accesses", optional_argument, 0, 'a'},
	{"stride", optional_argument, 0, 's'},
	{"max-size", optional_argument, 0, 'm'},
	{"forward", optional_argument, 0, 'f'},
	{"index", optional_argument, 0, 'i'},
	{"concurrent", optional_argument, 0, 'c'},
	{"huge-pages", optional_argument, 0, 't'},
	{0, 0, 0, 0}
};

/*
 * PMC related functions 
 */

static long perf_event_open(struct perf_event_attr *attr, pid_t pid, int cpu,
                            int group_fd, unsigned long flags) {
    return syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags);
}

static int open_dtlb_load_miss_counter(void) {
    struct perf_event_attr pe;
    memset(&pe, 0, sizeof(pe));
    pe.type = PERF_TYPE_HW_CACHE;
    pe.size = sizeof(pe);
    // DTLB + READ + MISS
    pe.config = (PERF_COUNT_HW_CACHE_DTLB) |
                ((uint64_t)PERF_COUNT_HW_CACHE_OP_READ << 8) |
                ((uint64_t)PERF_COUNT_HW_CACHE_RESULT_MISS << 16);
    pe.exclude_kernel = 1;   // user-space only
    pe.exclude_hv = 1;
    pe.disabled = 0;         // start counting immediately
    return perf_event_open(&pe, /*this thread*/0, /*any cpu*/-1, -1, 0);
}

static int open_instructions_counter(void) {
    struct perf_event_attr pe;
    memset(&pe, 0, sizeof(pe));
    pe.type = PERF_TYPE_HARDWARE;
    pe.size = sizeof(pe);
    pe.config = PERF_COUNT_HW_INSTRUCTIONS;
    pe.exclude_kernel = 1;
    pe.exclude_hv = 1;
    pe.disabled = 0;
    return perf_event_open(&pe, 0, -1, -1, 0);
}

static uint64_t read_counter(int fd) {
    uint64_t val = 0;
    if (read(fd, &val, sizeof(val)) != sizeof(val)) {
        perror("read");
    }
    return val;
}

/*
 * Original program
 */

static void usage(const char *prog)
{
	fprintf(stderr,
		"  Usage: %s [OPTIONS]\n"
		"  Options:\n"
		"  -l, --line-size	Size of a cache line in B (default %u)\n"
		"  -a, --accesses	Number of memory accesses for each memory size (default %u)\n"
		"  -s, --stride		Stride between two consecutive memory accesses in B (default %u)\n"
		"  -m, --max-size	Maximum size of tested memory in MiB (default %u)\n"
		"  -f, --forward		Forward memory scan (default backward)\n"
		"  -i, --index		Index-based memory scan (default pointer-based)\n"
		"  -c, --concurrent	Run the test on two concurrent threads\n"
		"  -t, --huge-pages	Use huge page allocations\n",
		"  -v, --pmc		Run the test with PMC data\n",
		prog, DEFAULT_CACHE_LINE_SIZE, DEFAULT_ACCESSES, DEFAULT_STRIDE,
		DEFAULT_MAX_SIZE / (1024 * 1024));

	exit(1);
}

static void parse_command_line(int argc, char **argv)
{
	int option_index, c;

	for (;;) {
		c = getopt_long(argc, argv, "l:a:s:m:fictv", long_options,
				&option_index);
		if (c == -1)
			break;

		switch (c) {
		case 'l':
			opt_line_sz = strtoul(optarg, NULL, 0);
			break;
		case 'a':
			opt_accesses = strtoul(optarg, NULL, 0);
			break;
		case 's':
			opt_stride = strtoul(optarg, NULL, 0);
			break;
		case 'm':
			opt_max_size = strtod(optarg, NULL) * 1024 * 1024;
			break;
		case 'f':
			opt_forward = 1;
			break;
		case 'i':
			opt_index_based = 1;
			break;
		case 'c':
			opt_concurrent = 1;
			break;
		case 't':
			opt_huge_pages = 1;
			break;
		case 'v':
			opt_use_pmc = 1;
			printf("Use PMC\n");
			break;
		default:
			usage(argv[0]);
		}
	}

	if (opt_line_sz == 0) {
		fprintf(stderr, "Cache line size must be > 0\n");
		usage(argv[0]);
	}

	if (opt_max_size < MIN_SIZE) {
		fprintf(stderr, "Max size can't be smaller than %u\n",
			MIN_SIZE);
		usage(argv[0]);
	}

	if (opt_max_size < opt_stride) {
		fprintf(stderr, "Max size can't be smaller than the stride "
			"(%u B)\n", opt_stride);
		usage(argv[0]);
	}

	if (opt_stride % opt_line_sz != 0) {
		fprintf(stderr, "Stride must be a multiple of the cache line "
			"size (%u B)\n", opt_line_sz);
		usage(argv[0]);
	}

	if (!opt_index_based && opt_stride < sizeof(void *)) {
		fprintf(stderr, "In pointer-based memory scan stride can't be "
			"smaller than the size of a pointer (%lu B)\n",
			sizeof(void *));
		usage(argv[0]);
	}
}

static unsigned long step(unsigned long size)
{
	if (size < 1024) {
		size = size * 2;
	} else if (size < 4 * 1024) {
		size += 1024;
	} else {
		unsigned long s;
		for (s = 4 * 1024; s <= size; s *= 2);
		size += s / 4;
	}

	/* Round to the next multiple of the cache line size */
	size = ((size - 1) / opt_line_sz + 1) * opt_line_sz;

	return size;
}

/* Uses the value of a variable so that the optimizer doesn't remove operations
 * on it
 */
static void use_value(long value)
{
	volatile long sink = value;
}

static void warmup_memory(char *mem, unsigned long size)
{
	long *data = (long *)mem;
	unsigned long nitems = size / sizeof(long);

	for (unsigned long i = 0; i < nitems; i++)
		use_value(data[i]);
}

static void compute_forward_pointers(char *mem, unsigned long size)
{
	unsigned long i;

	/* This loop creates N=(stride/line_size) chains of forward pointers */
	for (i = 0; i < size - opt_stride; i += opt_line_sz)
		*(void **)&mem[i] = (void *)&mem[i + opt_stride];

	/* This loop makes the last pointer of each chain point to the next
	 * chain (with proper wrapping)
	 */
	for (; i < size; i += opt_line_sz) {
		*(void **)&mem[i]
			= (void *)&mem[(i + opt_line_sz) % opt_stride];
	}
}

static void compute_backward_pointers(char *mem, unsigned long size)
{
	unsigned long i;

	/* This loop creates N=(stride/line_size) chains of backward pointers */
	for (i = 0; i < size - opt_stride; i += opt_line_sz)
		*(void **)&mem[i + opt_stride] = (void *)&mem[i];

	/* This loop makes the first pointer of each chain point to the previous
	 * chain (with proper wrapping)
	 */
	for (; i < size; i += opt_line_sz) {
		*(void **)&mem[(i + opt_line_sz) % opt_stride]
			= (void *)&mem[i];
	}
}

static double pointer_scan(char *mem, double *tlbMissRate)
{
	void **ptr = (void **)&mem[0];
	unsigned long tlb, ins;
	uint64_t tlb_start, tlb_end;
	uint64_t ins_start, ins_end;
	
	if (opt_use_pmc) {
		tlb_start = read_counter(fd_tlb);
		ins_start = read_counter(fd_ins);
	}

	struct timespec start;
	if (clock_gettime(CLOCK_MONOTONIC, &start)) {
		fprintf(stderr, "Error getting time: %s\n", strerror(errno));
		exit(1);
	}

	for (unsigned long i = 0; i < opt_accesses; i++)
		ptr = *ptr;

	struct timespec stop;
	if (clock_gettime(CLOCK_MONOTONIC, &stop)) {
		fprintf(stderr, "Error getting time: %s\n",
			strerror(errno));
		exit(1);
	}

	if (opt_use_pmc) {
		tlb_end = read_counter(fd_tlb);
		ins_end = read_counter(fd_ins);
	}

	use_value(*(long *)ptr);

	unsigned long elapsed = (stop.tv_sec - start.tv_sec)
				* 1000000000
				+ stop.tv_nsec - start.tv_nsec;
	if (opt_use_pmc) {
		tlb = tlb_end - tlb_start;
		ins = ins_end - ins_start;
		ins = ins == 0 ? 1 : ins;
		*tlbMissRate = tlb * 1.0 / ins * 100; 
	}

	return (double)elapsed / opt_accesses;
}

static double index_scan(char *mem, unsigned long size, double *tlbMissRate)
{
	unsigned noffsets = opt_stride / opt_line_sz;
	unsigned long nreads = size / opt_stride;
	unsigned long repetitions =
		(opt_accesses - 1) / (nreads * noffsets) + 1;
	unsigned long tlb, ins;
	uint64_t tlb_start, tlb_end;
	uint64_t ins_start, ins_end;
	
	if (opt_use_pmc) {
		tlb_start = read_counter(fd_tlb);
		ins_start = read_counter(fd_ins);
	}

	struct timespec start;
	if (clock_gettime(CLOCK_MONOTONIC, &start)) {
		fprintf(stderr, "Error getting time: %s\n", strerror(errno));
		exit(1);
	}

	unsigned long i, j;
	unsigned offset;
	long total = 0;
	for (i = 0; i < repetitions; i++) {
		for (offset = 0; offset < opt_stride; offset += opt_line_sz) {
			for (j = offset; j < size; j += opt_stride)
				total += *(long *)(mem + j);
		}
	}

	struct timespec stop;
	if (clock_gettime(CLOCK_MONOTONIC, &stop)) {
		fprintf(stderr, "Error getting time: %s\n",
			strerror(errno));
		exit(1);
	}
	
	if (opt_use_pmc) {
		tlb_end = read_counter(fd_tlb);
		ins_end = read_counter(fd_ins);
	}

	use_value(total);

	unsigned long elapsed = (stop.tv_sec - start.tv_sec)
				* 1000000000
				+ stop.tv_nsec - start.tv_nsec;
	unsigned long accesses = repetitions * noffsets * nreads;
	if (opt_use_pmc) {
		tlb = tlb_end - tlb_start;
		ins = ins_end - ins_start;
		ins = ins == 0 ? 1 : ins;
		*tlbMissRate = tlb * 1.0 / ins * 100; 
	}

	return (double)elapsed / accesses;
}

static double scan(long id, char *mem, unsigned long size, double *tlbMissRate)
{
	if (!opt_index_based) {
		if (opt_forward)
			compute_forward_pointers(mem, size);
		else
			compute_backward_pointers(mem, size);
	}

	if (opt_concurrent) {
		/* Wait for other thread to start the test */
		__atomic_store_n(&ready[id], 1, __ATOMIC_SEQ_CST);
		while (!__atomic_load_n(&ready[id ^ 1], __ATOMIC_SEQ_CST));
	}

	double latency;
	if (opt_index_based)
		latency = index_scan(mem, size, tlbMissRate);
	else
		latency = pointer_scan(mem, tlbMissRate);

	if (opt_concurrent) {
		/* Wait for other thread to complete the test */
		__atomic_store_n(&ready[id ^ 1], 0, __ATOMIC_SEQ_CST);
		while (__atomic_load_n(&ready[id], __ATOMIC_SEQ_CST));
	}

	return latency;
}

static void *run_test(void *arg)
{
	char *mem;
	long id = (long)arg;

	if (opt_huge_pages) {
		mem = mmap(NULL, opt_max_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
		if (mem == MAP_FAILED) {
			fprintf(stderr, "Error allocating huge pages: %s\n",
					strerror(errno));
			fprintf(stderr, "Make sure huge pages available: cat /proc/meminfo  | grep -E '(HugePages_Free|Hugepagesize'\n");
			fprintf(stderr, "Add more otherwise: echo 1000 > /proc/sys/vm/nr_hugepages\n");
			exit(1);
		}
	} else {
		mem = malloc(opt_max_size);
		if (!mem) {
			fprintf(stderr, "Error allocating memory: %s\n",
					strerror(errno));
			exit(1);
		}
	}

	if (opt_use_pmc) {
		fd_tlb = open_dtlb_load_miss_counter();
   		if (fd_tlb < 0) { perror("open DTLB miss"); exit(1); }
    		fd_ins = open_instructions_counter();
    		if (fd_ins < 0) { perror("open instructions"); exit(1); }
	}

	warmup_memory(mem, opt_max_size);

	unsigned long size;
	for (size = MIN_SIZE < opt_stride ? opt_stride : MIN_SIZE;
	     size <= opt_max_size;
	     size = step(size)) {
		double tlbMissRate = 0.0;
		double latency = scan(id, mem, size, &tlbMissRate);

		printf("%ld, %.5f, %.3f, %.3f%%\n", id, (double)size / (1024 * 1024),
		       latency, tlbMissRate);
	}

	if (opt_use_pmc) {
		close(fd_ins);
		close(fd_tlb);
	}

	if (opt_huge_pages)
		munmap(mem, opt_max_size);
	else
		free(mem);
}

int main(int argc, char *argv[])
{
	pthread_t sec_thread;

	parse_command_line(argc, argv);

	printf("Running %s %s scan on %s.\n",
	       opt_forward ? "forward" : "backward",
	       opt_index_based ? "index-based" : "pointer-based",
	       opt_concurrent ? "two threads" : "one thread");
	printf("Cache line size %u B, max memory size %lu MiB.\n", opt_line_sz,
	       opt_max_size / (1024 * 1024));
	if (opt_huge_pages)
		printf("Using Huge Pages.\n");
	printf("Performing %lu accesses per size.\n\n", opt_accesses);

	printf("Thread, Mem size (MiB), Access latency (ns), TLB miss rate\n");

	if (opt_concurrent) {
		if (pthread_create(&sec_thread, NULL, run_test, (void *)1)) {
			fprintf(stderr, "Error creating secondary thread: %s\n",
				strerror(errno));
			exit(1);
		}
	}

	run_test((void *)0);

	if (opt_concurrent) {
		if (pthread_join(sec_thread, NULL)) {
			fprintf(stderr, "Error joining secondary thread: %s\n",
				strerror(errno));
			exit(1);
		}
	}

	return 0;
}
