#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/futex.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>
#define TASK_COUNT ((uint8_t)(sizeof(tasks) / sizeof(*tasks)))
#define NSECS_RANGE 999999999
// #define NSECS_RANGE 500000000UL

// TODO: cpu switching

#pragma clang diagnostic ignored "-Wparentheses"

struct task_args {
	void *args;
	uint8_t state;
};

typedef void (*task_fn_t)(struct task_args *);
struct task_queue {
	task_fn_t *queue;
	_Atomic(uint32_t) lock_ftx;
};

struct thread_args {
	struct task_queue *task_queue;
	uint8_t thread_id;
};

_Atomic(uint32_t) thread_ftx = 0;

inline long futex_wait(uint32_t *uaddr, uint32_t val,
                       const struct timespec *timeout) {
	return syscall(SYS_futex, uaddr, FUTEX_WAIT, val, timeout);
}

inline long futex_wake_all(uint32_t *uaddr) {
	return syscall(SYS_futex, uaddr, FUTEX_WAKE, INT_MAX);
}

#define futex_wait(uaddr, val, timeout)                                        \
	_Generic((uaddr), uint32_t *: futex_wait, _Atomic uint32_t *: futex_wait)( \
	    (uint32_t *)(uaddr), val, timeout)

#define futex_wake_all(uaddr)                                                  \
	_Generic((uaddr),                                                          \
	    uint32_t *: futex_wake_all,                                            \
	    _Atomic uint32_t *: futex_wake_all)((uint32_t *)(uaddr))

inline void lock_grab_ftx_sleep(_Atomic uint32_t *ftx,
                                struct timespec *timeout) {
	uint32_t exp = 0;
	if (!atomic_compare_exchange_strong(ftx, &exp, 1))
		futex_wait(ftx, exp, timeout);
}

inline void lock_release_ftx(_Atomic uint32_t *ftx) {
	atomic_store(ftx, 0);
	futex_wake_all(ftx);
}

struct cpu_data {
	uint16_t cpu_id;
	uint16_t capacity;
	uint8_t is_primary; // Added flag: 1 for primary (min usable ID in core), 0
	                    // for sibling
};

static int cmp_priority(const void *a, const void *b) {
	const struct cpu_data *ca = a;
	const struct cpu_data *cb = b;

	// Primaries (1) come before siblings (0)
	if (ca->is_primary != cb->is_primary) {
		return cb->is_primary - ca->is_primary; // Positive if cb primary and ca
		                                        // not (cb before ca)
	}

	// Within group, sort by capacity ascending
	if (ca->capacity != cb->capacity) {
		return (ca->capacity > cb->capacity) - (ca->capacity < cb->capacity);
	}

	// Then by cpu_id ascending
	return (ca->cpu_id > cb->cpu_id) - (ca->cpu_id < cb->cpu_id);
}

struct RGB {
	uint8_t r, g, b;
};

struct ColorStop {
	float position; // 0.0 to 1.0
	unsigned char r, g, b;
};

struct CPU_STAT {
	unsigned int total;
	unsigned int idle;
};

struct CPU_STAT_USG {
	struct CPU_STAT *stats;
	unsigned int usg;
	struct RGB color;
};

struct CPU_USG_MTX {
	_Atomic(uint32_t) lock;
	unsigned int usg;
	struct RGB color;
} cpu_usg_mtx;

static float clamp01(float x) { return fminf(fmaxf(x, 0.0f), 1.0f); }

struct RGB gradient_color(float value, float min, float max,
                          const struct ColorStop *stops, int stop_count) {
	if (stop_count < 2)
		return (struct RGB){0, 0, 0};

	/* Normalize value to 0–1 */
	float t = (value - min) / (max - min);
	t = clamp01(t);

	/* Find which two stops we are between */
	for (int i = 0; i < stop_count - 1; i++) {
		if (t >= stops[i].position && t <= stops[i + 1].position) {

			float local_t = (t - stops[i].position) /
			                (stops[i + 1].position - stops[i].position);

			/* Linear interpolation per channel */
			unsigned char r =
			    stops[i].r + local_t * (stops[i + 1].r - stops[i].r);

			unsigned char g =
			    stops[i].g + local_t * (stops[i + 1].g - stops[i].g);

			unsigned char b =
			    stops[i].b + local_t * (stops[i + 1].b - stops[i].b);

			return (struct RGB){r, g, b};
		}
	}

	/* Fallback (edge case) */
	return (struct RGB){stops[stop_count - 1].r, stops[stop_count - 1].g,
	                    stops[stop_count - 1].b};
}

void get_cpu_usage(struct CPU_STAT *stat) {
	FILE *FPcpu = fopen("/proc/stat", "r");
	unsigned int user, nice, system, idle, iowait, irq, softirq, steal, guest,
	    guest_nice;
	fscanf(FPcpu, "cpu  %u %u %u %u %u %u %u %u %u %u", &user, &nice, &system,
	       &idle, &iowait, &irq, &softirq, &steal, &guest, &guest_nice);
	fclose(FPcpu);
	stat->total = user + nice + system + idle + iowait + irq + softirq + steal +
	              guest + guest_nice;
	stat->idle = idle + iowait;
}

void compute_cpu_usage(struct task_args *args) {
	struct CPU_STAT_USG *usg_p = args->args;

	get_cpu_usage(&usg_p->stats[1]);
	if (usg_p->stats[1].total - usg_p->stats[0].total == 0) {
		usg_p->usg = 0;
	} else {
		usg_p->usg = (((usg_p->stats[1].total - usg_p->stats[0].total) -
		               (usg_p->stats[1].idle - usg_p->stats[0].idle)) *
		              100u) /
		             (usg_p->stats[1].total - usg_p->stats[0].total);
	}
	usg_p->stats[0] = usg_p->stats[1];
	struct RGB rgb = gradient_color(
	    (float)usg_p->usg, 0.0f, 100.0f,
	    (const struct ColorStop[]){
	        {0.0f, 255, 255, 255}, {0.5f, 255, 255, 0}, {1.0f, 255, 0, 0}},
	    3);

	lock_grab_ftx_sleep(&cpu_usg_mtx.lock, NULL);
	cpu_usg_mtx.usg = usg_p->usg;
	cpu_usg_mtx.color = rgb;
	lock_release_ftx(&cpu_usg_mtx.lock);

	args->state ^= 1;
}

task_fn_t const tasks[] = {compute_cpu_usage};

[[noreturn]] void *task_dispatcher(void *args) {
	struct thread_args *thread_args = args;
	struct task_args task_args[TASK_COUNT] = {0};

	struct CPU_STAT cpu_stat[2] = {0};
	struct CPU_STAT_USG cpu_usg = {.stats = cpu_stat};
	task_args[0].args = &cpu_usg;

	futex_wait(&thread_ftx, 0, nullptr);
	task_fn_t task = (thread_args->task_queue->queue[thread_args->thread_id]);
	thread_args->task_queue->queue[thread_args->thread_id] = nullptr;
	task(&task_args[thread_args->thread_id]);

	for (;;) {
		bool ftx_last_val = thread_ftx;
		lock_grab_ftx_sleep(&thread_args->task_queue->lock_ftx, nullptr);
		task_fn_t *fn;
		task_fn_t *end = &thread_args->task_queue->queue[TASK_COUNT - 1];
		for ((fn = thread_args->task_queue->queue); fn <= end && !(*fn); ++fn)
			;
		if (fn > end) {
			lock_release_ftx(&thread_args->task_queue->lock_ftx);
			if (futex_wait(&thread_ftx, ftx_last_val, nullptr) == -1) {
				if (errno == EAGAIN) {
					/*TODO: error*/
				} else { /*TODO: error*/
				}
			}
		} else {
			task = *fn;
			*fn = nullptr;
			atomic_store(&thread_args->task_queue->lock_ftx, 0);
			futex_wake_all((uint32_t *)&thread_args->task_queue->lock_ftx);
			task(&task_args[fn - thread_args->task_queue->queue]);
		}
	}
}

int main(void) {
    struct timespec mts = {0}, rts;
    struct tm localtm;
    task_fn_t task_queue[TASK_COUNT];
    memcpy(task_queue, tasks, sizeof(tasks));
#ifdef BUILD_NATIVE
    pthread_t threads[TOTAL_NPROC > TASK_COUNT ? TASK_COUNT : TOTAL_NPROC];
#else
    pthread_t threads[({
        long int n = sysconf(_SC_NPROCESSORS_CONF);
        n > TASK_COUNT ? TASK_COUNT : n;
    })];
#endif
    cpu_set_t cpuset;
    sched_getaffinity(0, sizeof(cpu_set_t), &cpuset);
    const uint8_t nproc_usable_needed = ({
        __auto_type n = CPU_COUNT(&cpuset);
        n > TASK_COUNT ? TASK_COUNT : n;
    });
    struct task_queue queue = {task_queue, 0};
    struct thread_args thread_args[nproc_usable_needed];
    const uint16_t nproc_usable = CPU_COUNT(&cpuset);
    {
        char path[64];
        char path_topo[128];
        char buf[256];
        struct cpu_data usable_cpus[nproc_usable];
        struct cpu_data *cpulistp = usable_cpus;
        for (__typeof__(nproc_usable + 0) i = 0; i < TOTAL_NPROC; ++i) {
            if (CPU_ISSET(i, &cpuset)) {
                cpulistp->cpu_id = i;
                // Read capacity
                snprintf(path, sizeof(path),
                         "/sys/devices/system/cpu/cpu%d/cpu_capacity", i);
                FILE *fp = fopen(path, "r");
                fscanf(fp, "%" SCNu16, &cpulistp->capacity);
                fclose(fp);
                // Read core_cpus_list to determine if primary
                snprintf(
                    path_topo, sizeof(path_topo),
                    "/sys/devices/system/cpu/cpu%d/topology/core_cpus_list", i);
                FILE *fp_topo = fopen(path_topo, "r");
                if (fp_topo == nullptr) {
                    // Error handling: assume it exists, or handle as needed
                    perror("Failed to open core_cpus_list");
                    cpulistp->is_primary = 1; // Default to primary on error
                } else {
                    fgets(buf, sizeof(buf), fp_topo);
                    fclose(fp_topo);
                    // Parse buf to find min usable sibling ID
                    uint16_t min_sibling = UINT16_MAX;
                    char *token = strtok(buf, ",");
                    while (token != nullptr) {
                        // Skip leading/trailing spaces (sscanf handles leading)
                        if (strchr(token, '-')) {
                            // Range: a-b
                            uint16_t start, end;
                            if (sscanf(token, "%hu-%hu", &start, &end) == 2) {
                                for (uint16_t j = start; j <= end; ++j) {
                                    if (CPU_ISSET(j, &cpuset) &&
                                        j < min_sibling) {
                                        min_sibling = j;
                                    }
                                }
                            }
                        } else {
                            // Single ID
                            uint16_t j;
                            if (sscanf(token, "%hu", &j) == 1) {
                                if (CPU_ISSET(j, &cpuset) && j < min_sibling) {
                                    min_sibling = j;
                                }
                            }
                        }
                        token = strtok(nullptr, ",");
                    }
                    // Set is_primary
                    cpulistp->is_primary = (i == min_sibling) ? 1 : 0;
                }
                ++cpulistp;
            }
        }
        qsort(usable_cpus, nproc_usable, sizeof(struct cpu_data), cmp_priority);
        pthread_attr_t attrs[nproc_usable_needed];
        for (uint8_t i = 0; i < nproc_usable_needed; ++i) {
            pthread_attr_init(&attrs[i]);
            cpu_set_t thread_cpuset;
            CPU_ZERO(&thread_cpuset);
            CPU_SET(usable_cpus[i].cpu_id, &thread_cpuset);
            pthread_attr_setaffinity_np(&attrs[i], sizeof(thread_cpuset),
                                        &thread_cpuset);
            thread_args[i].thread_id = i;
            thread_args[i].task_queue = &queue;
            pthread_create(&threads[i], &attrs[i], task_dispatcher,
                           &thread_args[i]);
            pthread_attr_destroy(&attrs[i]);
        }
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    puts("{\"version\":1}\n[");
    clock_gettime(CLOCK_REALTIME, &rts);
    mts.tv_nsec = NSECS_RANGE - rts.tv_nsec;
    clock_nanosleep(CLOCK_MONOTONIC, 0, &mts, nullptr);
    for (;;) {
        clock_gettime(CLOCK_REALTIME, &rts);
        mts.tv_nsec = (NSECS_RANGE - (rts.tv_nsec % NSECS_RANGE)) % NSECS_RANGE;
        localtime_r(({
            rts.tv_nsec++;
            &rts.tv_sec;
        }),
                    &localtm);
        memcpy(task_queue, tasks, sizeof(tasks));
        atomic_fetch_xor(&thread_ftx, 1);
        futex_wake_all(&thread_ftx);
		clock_nanosleep(CLOCK_MONOTONIC, 0, &mts, nullptr);
        lock_grab_ftx_sleep(&cpu_usg_mtx.lock, nullptr);
        printf("["
               "{\"full_text\":\"CPU: %u%%\", \"color\": \"#%02x%02x%02x\"},"
               "{\"full_text\":\"%02d:%02d:%02d\"}"
               "],",
               cpu_usg_mtx.usg, cpu_usg_mtx.color.r, cpu_usg_mtx.color.g, cpu_usg_mtx.color.b,
               localtm.tm_hour, localtm.tm_min, localtm.tm_sec);
        lock_release_ftx(&cpu_usg_mtx.lock);
    }
}
