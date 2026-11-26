// SPDX-License-Identifier: GPL-2.0
/*
 * uart-a fix2 (Sol R1-5, Documentation/crownlte/sleep-1.md 20.6): the
 * trial sleep watch's stack lines. e9810-sleep-watch-test.sh extracts the
 * real e9sw_task_stacks() and e9sw_pm_task_stack() (and the constants and
 * struct e9sw_cb they use) into watch-stacks.h; this runs them, in the
 * reports' order, against mocked tasks: the PM task's stack comes first
 * and always (also when it is in flight behind four other blocked tasks
 * that use up the stack quota, the case fix6 skipped), never twice; the
 * quota still caps the other in-flight tasks; a running or missing PM task
 * prints its line and no stack.
 */
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

typedef unsigned long long u64;
typedef unsigned char u8;
typedef short s16;
typedef int pid_t;

#define CONFIG_STACKTRACE 1
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define PIDTYPE_PID 0

struct device;
struct task_struct {
	char comm[16];
	int pid;
	bool curr;
	char state;
	unsigned int cpu;
};

static char out[64][512];
static unsigned int nout;

static void e9sw_emit(const char *fmt, ...)
{
	va_list ap;

	assert(nout < 64);
	va_start(ap, fmt);
	vsnprintf(out[nout++], sizeof(out[0]), fmt, ap);
	va_end(ap);
}

/* the kernel's: the characters written, never more than @size - 1 */
static int scnprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (!size)
		return 0;
	va_start(ap, fmt);
	n = vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	return n < 0 ? 0 : (size_t)n >= size ? (int)size - 1 : n;
}

static struct task_struct tasks[8];
static int init_pid_ns;

static bool task_curr(const struct task_struct *t)
{
	return t->curr;
}

static unsigned int task_cpu(const struct task_struct *t)
{
	return t->cpu;
}

static char task_state_to_char(const struct task_struct *t)
{
	return t->state;
}

static int task_pid_nr(const struct task_struct *t)
{
	return t->pid;
}

#define find_pid_ns(pid, ns) ((void)(ns), (pid))

static struct task_struct *pid_task(int pid, int type)
{
	unsigned int i;

	assert(type == PIDTYPE_PID);
	for (i = 0; i < ARRAY_SIZE(tasks); i++)
		if (tasks[i].pid == pid)
			return &tasks[i];
	return NULL;
}

/* one frame: the pid, so a line says whose stack it is */
static unsigned int stack_trace_save_tsk(struct task_struct *t,
					 unsigned long *ent, unsigned int n,
					 unsigned int skip)
{
	assert(n >= 1 && !skip);
	ent[0] = 0x1000UL * (unsigned long)t->pid;
	return 1;
}

#include "watch-stacks.h"

static unsigned int count(const char *s)
{
	unsigned int i, n = 0;

	for (i = 0; i < nout; i++)
		n += !!strstr(out[i], s);
	return n;
}

static unsigned int first(const char *s)
{
	unsigned int i;

	for (i = 0; i < nout; i++)
		if (strstr(out[i], s))
			break;
	return i;
}

static void setup(void)
{
	unsigned int i;

	memset(tasks, 0, sizeof(tasks));
	for (i = 0; i < ARRAY_SIZE(tasks); i++) {
		snprintf(tasks[i].comm, sizeof(tasks[i].comm), "t%u", i);
		tasks[i].pid = 100 + (int)i;
		tasks[i].state = 'D';
	}
	nout = 0;
}

/* the reports' sequence (e9sw_stage2(), e9sw_panic_report()) */
static void report(pid_t pm, const struct e9sw_cb *show, unsigned int nf)
{
	const struct task_struct *pm_task = e9sw_pm_task_stack(pm, show, nf);

	e9sw_task_stacks(show, nf, pm_task);
}

int main(void)
{
	struct e9sw_cb show[6] = { };
	unsigned int i, scenarios = 0;

	assert(E9SW_STACKS == 4);

	/* the PM task (t4) in flight behind four blocked in-flight tasks */
	setup();
	for (i = 0; i < 5; i++)
		show[i].task = &tasks[i];
	report(104, show, 5);
	assert(count("PM task t4:104: state D, in a device PM callback (listed above)\n") == 1);
	assert(count("stack t4:104:") == 1);
	assert(first("stack t4:104:") < first("stack t0:100:"));
	for (i = 0; i < 4; i++) {
		char want[32];

		snprintf(want, sizeof(want), "stack t%u:%u:", i, 100 + i);
		assert(count(want) == 1);
	}
	assert(count("stack ") == 5);
	scenarios++;

	/* the PM task in flight first: printed once, the others after it */
	setup();
	report(100, show, 5);
	assert(count("stack t0:100:") == 1 && first("stack t0:100:") == 1);
	assert(count("stack ") == 5);
	scenarios++;

	/* not in flight: its stack first, the quota still caps the others */
	setup();
	for (i = 0; i < 6; i++)
		show[i].task = &tasks[i];
	report(107, show, 6);
	assert(count("PM task t7:107: state D, not in a device PM callback\n") == 1);
	assert(first("stack t7:107:") == 1);
	assert(count("stack ") == 1 + 4 && !count("stack t4:") && !count("stack t5:"));
	scenarios++;

	/* running: its line, no stack (its CPU line has the pc), skipped below */
	setup();
	tasks[2].curr = true;
	tasks[2].cpu = 3;
	report(102, show, 5);
	assert(count("PM task t2:102: running on cpu3") == 1);
	assert(!count("stack t2:") && count("stack ") == 4);
	scenarios++;

	/* not found: the line, the in-flight stacks as before */
	setup();
	report(0, show, 5);
	assert(count("PM task 0: not found\n") == 1 && count("stack ") == 4);
	setup();
	report(999, show, 2);
	assert(count("PM task 999: not found\n") == 1 && count("stack ") == 2);
	scenarios += 2;

	/* nothing in flight (r18): the PM task's stack alone */
	setup();
	report(103, show, 0);
	assert(count("PM task t3:103: state D, not in a device PM callback\n") == 1);
	assert(count("stack ") == 1 && first("stack t3:103:") == 1);
	scenarios++;

	printf("e9810-sleep-watch-stack-test: %u scenarios OK\n", scenarios);
	return 0;
}
