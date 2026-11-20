/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * The DC worker (plan P1c 5.3): one kernel thread owns DC; every DC call is
 * posted to it through host_run_big_stack and runs on a 128 KiB area stack
 * instead of the 16 KiB kernel stack (KERNEL_STACK_SIZE, kernel.h), which
 * spawn_kernel_thread cannot enlarge. The switch is a 10-instruction
 * trampoline: Haiku finds the current thread through %gs, and kernel-mode
 * interrupts push onto whatever %rsp is, so running on another stack is
 * safe; there is no guard page, so the stack is painted and checked
 * (canary at the bottom, high-water mark by scan).
 */
#include "host.h"
#include "hdcn_os.h"

#include <string.h>

#define BIG_STACK	(128 * 1024)
#define PAINT		0x5a5aa5a5u
#define CANARY_WORDS	64

/* void rdcn_call_on_stack(void (*fn)(void*), void* arg, void* top) */
__asm__(
	".text\n"
	".p2align 4\n"
	".type rdcn_call_on_stack, @function\n"
	"rdcn_call_on_stack:\n"
	"	push %rbp\n"
	"	mov %rsp, %rbp\n"
	"	push %rbx\n"
	"	mov %rsp, %rbx\n"		/* old stack in a callee-saved register */
	"	mov %rdx, %rsp\n"		/* top is 16-byte aligned */
	"	mov %rdi, %rax\n"
	"	mov %rsi, %rdi\n"
	"	call *%rax\n"
	"	mov %rbx, %rsp\n"
	"	pop %rbx\n"
	"	pop %rbp\n"
	"	ret\n"
	".size rdcn_call_on_stack, .-rdcn_call_on_stack\n");
void rdcn_call_on_stack(void (*fn)(void*), void* arg, void* top);

static area_id sStackArea = -1;
static uint32* sStack;
static thread_id sThread = -1;
static sem_id sRequest = -1, sDone = -1, sLock = -1;
static void (*sFn)(void*);
static void* sArg;
static volatile bool sQuit;

int
hdcn_on_dc_worker(void)
{
	return sThread >= 0 && find_thread(NULL) == sThread;
}

static int32
worker_main(void* unused)
{
	for (;;) {
		if (acquire_sem(sRequest) != B_OK || sQuit)
			break;
		rdcn_call_on_stack(sFn, sArg, (uint8*)sStack + BIG_STACK);
		if (sStack[0] != PAINT || sStack[CANARY_WORDS - 1] != PAINT)
			report("worker: STACK CANARY HIT (big stack overflowed)\n");
		release_sem(sDone);
	}
	return 0;
}

status_t
worker_start(void)
{
	void* addr;
	if (sThread >= 0)
		return B_OK;
	sStackArea = create_area("radeon_dcn dc stack", &addr, B_ANY_KERNEL_ADDRESS,
		BIG_STACK, B_FULL_LOCK, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (sStackArea < 0)
		return sStackArea;
	sStack = addr;
	for (uint32 i = 0; i < BIG_STACK / 4; i++)
		sStack[i] = PAINT;
	sRequest = create_sem(0, "radeon_dcn dc request");
	sDone = create_sem(0, "radeon_dcn dc done");
	sLock = create_sem(1, "radeon_dcn dc lock");
	if (sRequest < 0 || sDone < 0 || sLock < 0) {
		worker_stop();
		return B_NO_MORE_SEMS;
	}
	sQuit = false;
	sThread = spawn_kernel_thread(worker_main, "radeon_dcn dc worker",
		B_NORMAL_PRIORITY, NULL);
	if (sThread < 0) {
		status_t st = sThread;
		worker_stop();
		return st;
	}
	return resume_thread(sThread);
}

void
worker_stop(void)
{
	if (sThread >= 0) {
		status_t ret;
		sQuit = true;
		release_sem(sRequest);
		wait_for_thread(sThread, &ret);
		sThread = -1;
	}
	if (sRequest >= 0)
		delete_sem(sRequest);
	if (sDone >= 0)
		delete_sem(sDone);
	if (sLock >= 0)
		delete_sem(sLock);
	sRequest = sDone = sLock = -1;
	if (sStackArea >= 0)
		delete_area(sStackArea);
	sStackArea = -1;
	sStack = NULL;
}

status_t
host_run_big_stack(void* h, void (*fn)(void*), void* arg)
{
	if (sThread < 0)
		return B_NO_INIT;
	if (hdcn_on_dc_worker()) {	/* already on the big stack */
		fn(arg);
		return B_OK;
	}
	status_t st = acquire_sem(sLock);
	if (st != B_OK)
		return st;
	sFn = fn;
	sArg = arg;
	release_sem(sRequest);
	st = acquire_sem(sDone);
	release_sem(sLock);
	return st;
}

uint32
worker_stack_high_water(void)
{
	uint32 i = 0;
	if (sStack == NULL)
		return 0;
	while (i < BIG_STACK / 4 && sStack[i] == PAINT)
		i++;
	return BIG_STACK - i * 4;
}

/*
 * P1c.1c self-test (no GPU access): the trampoline, the stack paint, and
 * the FPU wrapper on the worker. Inside DC_FP_START the MXCSR must be the
 * default 0x1f80 whatever the caller had, and DC_FP_END must restore it.
 */
void dc_fpu_begin(const char* function_name, const int line);
void dc_fpu_end(const char* function_name, const int line);

struct selftest {
	uint32 mxcsrBefore, mxcsrInside, mxcsrAfter;
	uint32 depthBytes;
};

static uint32
stmxcsr(void)
{
	uint32 v;
	__asm__ __volatile__("stmxcsr %0" : "=m"(v));
	return v;
}

/* ~8 KiB of stack in 16 frames of 512 bytes, so the high-water mark moves */
static uint32 __attribute__((noinline))
recurse(int n)
{
	volatile uint8 pad[512];
	pad[0] = n;
	pad[511] = n;
	return n == 0 ? pad[0] : recurse(n - 1) + pad[511];
}

static void
ldmxcsr(uint32 v)
{
	__asm__ __volatile__("ldmxcsr %0" : : "m"(v));
}

static void
selftest_fn(void* arg)
{
	struct selftest* t = arg;
	uint32 orig = stmxcsr();
	/* a caller MXCSR that is not the default (FTZ + DAZ set), as user code may leave */
	ldmxcsr(orig | 0x8040);
	t->mxcsrBefore = stmxcsr();
	dc_fpu_begin(__func__, __LINE__);
	t->mxcsrInside = stmxcsr();
	dc_fpu_end(__func__, __LINE__);
	t->mxcsrAfter = stmxcsr();
	ldmxcsr(orig);
	t->depthBytes = recurse(16);
}

void
worker_selftest(void)
{
	struct selftest t = { 0 };
	uint32 hw0;
	status_t st = worker_start();
	if (st != B_OK) {
		report("selftest: worker_start: %s\n", strerror(st));
		return;
	}
	hw0 = worker_stack_high_water();
	st = host_run_big_stack(NULL, selftest_fn, &t);
	report("selftest: run on the %u KiB worker stack: %s; high water %u -> %u bytes;"
		" MXCSR before 0x%04x inside 0x%04x (want 0x1f80) after 0x%04x (want before);"
		" canary %s\n", BIG_STACK / 1024, st == B_OK ? "ok" : strerror(st), hw0,
		worker_stack_high_water(), t.mxcsrBefore, t.mxcsrInside, t.mxcsrAfter,
		sStack[0] == PAINT && sStack[CANARY_WORDS - 1] == PAINT ? "intact" : "HIT");
	report("selftest: %s\n", st == B_OK && t.mxcsrInside == 0x1f80
		&& t.mxcsrAfter == t.mxcsrBefore && t.mxcsrBefore != 0x1f80 ? "PASS" : "FAIL");
}
