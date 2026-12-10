#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <psp2kern/kernel/cpu.h>
#include <psp2kern/kernel/debug.h>
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/threadmgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/lowio/pervasive.h>
#include <psp2kern/io/fcntl.h>
#include <psp2kern/display.h>
#include <psp2kern/power.h>
#include <psp2kern/kernel/syscon.h>
#include <psp2kern/kernel/sysroot.h>
#include <psp2kern/kernel/uart.h>
#include <taihen.h>
#include "config.h"
#include "android.h"

/* UART1: a DevKit's CP relays it to its USB console; UART0 reaches no host there. */
#define LOADER_UART 1

#define LOG(s, ...) \
	do { \
		char _buffer[256]; \
		snprintf(_buffer, sizeof(_buffer), s, ##__VA_ARGS__); \
		uart_print(_buffer); \
	} while (0)

void _start() __attribute__ ((weak, alias ("module_start")));

#define ALIGN(x, a)	(((x) + ((a) - 1)) & ~((a) - 1))

typedef struct SceSysconResumeContext {
	unsigned int size;
	unsigned int unk;
	unsigned int buff_vaddr;
	unsigned int resume_func_vaddr;
	unsigned int SCTLR;
	unsigned int ACTLR;
	unsigned int CPACR;
	unsigned int TTBR0;
	unsigned int TTBR1;
	unsigned int TTBCR;
	unsigned int DACR;
	unsigned int PRRR;
	unsigned int NMRR;
	unsigned int VBAR;
	unsigned int CONTEXTIDR;
	unsigned int TPIDRURW;
	unsigned int TPIDRURO;
	unsigned int TPIDRPRW;
	unsigned int unk2[6];
	unsigned long long time;
} SceSysconResumeContext;

extern void resume_function(void);

static unsigned int *get_lvl1_page_table_va(void);
static int find_paddr(uint32_t paddr, const void *vaddr_start, unsigned int range, void **found_vaddr);
static int alloc_phycont(unsigned int size, unsigned int alignment,  SceUID *uid, void **addr);
static int load_file_phycont(const char *path, unsigned int reserve, SceUID *uid, void **addr,
			     unsigned int *size);
static void uart_print(const char *str);

static tai_hook_ref_t SceSyscon_ksceSysconResetDevice_ref;
static SceUID SceSyscon_ksceSysconResetDevice_hook_uid = -1;
static tai_hook_ref_t SceSyscon_ksceSysconSendCommand_ref;
static SceUID SceSyscon_ksceSysconSendCommand_hook_uid = -1;

static tai_hook_ref_t SceLowio_kscePervasiveUartResetEnable_ref;
static SceUID SceLowio_kscePervasiveUartResetEnable_hook_uid = -1;
static tai_hook_ref_t SceLowio_ScePervasiveForDriver_81A155F1_ref;
static SceUID SceLowio_ScePervasiveForDriver_81A155F1_hook_uid = -1;

static SceSysconResumeContext resume_ctx;
static uintptr_t resume_ctx_paddr;
static unsigned int resume_ctx_buff[32];
/*
 * Global variables used by the resume function.
 */
uintptr_t payload_load_paddr;
unsigned int payload_size;
uintptr_t kbl_param_paddr;
void *lvl1_pt_va;

static void setup_payload(void)
{
	memset(&resume_ctx, 0, sizeof(resume_ctx));
	resume_ctx.size = sizeof(resume_ctx);
	resume_ctx.buff_vaddr = (unsigned int )resume_ctx_buff;
	resume_ctx.resume_func_vaddr = (unsigned int)&resume_function;
	asm volatile("mrc p15, 0, %0, c1, c0, 0\n\t" : "=r"(resume_ctx.SCTLR));
	asm volatile("mrc p15, 0, %0, c1, c0, 1\n\t" : "=r"(resume_ctx.ACTLR));
	asm volatile("mrc p15, 0, %0, c1, c0, 2\n\t" : "=r"(resume_ctx.CPACR));
	asm volatile("mrc p15, 0, %0, c2, c0, 0\n\t" : "=r"(resume_ctx.TTBR0));
	asm volatile("mrc p15, 0, %0, c2, c0, 1\n\t" : "=r"(resume_ctx.TTBR1));
	asm volatile("mrc p15, 0, %0, c2, c0, 2\n\t" : "=r"(resume_ctx.TTBCR));
	asm volatile("mrc p15, 0, %0, c3, c0, 0\n\t" : "=r"(resume_ctx.DACR));
	asm volatile("mrc p15, 0, %0, c10, c2, 0\n\t" : "=r"(resume_ctx.PRRR));
	asm volatile("mrc p15, 0, %0, c10, c2, 1\n\t" : "=r"(resume_ctx.NMRR));
	asm volatile("mrc p15, 0, %0, c12, c0, 0\n\t" : "=r"(resume_ctx.VBAR));
	asm volatile("mrc p15, 0, %0, c13, c0, 1\n\t" : "=r"(resume_ctx.CONTEXTIDR));
	asm volatile("mrc p15, 0, %0, c13, c0, 2\n\t" : "=r"(resume_ctx.TPIDRURW));
	asm volatile("mrc p15, 0, %0, c13, c0, 3\n\t" : "=r"(resume_ctx.TPIDRURO));
	asm volatile("mrc p15, 0, %0, c13, c0, 4\n\t" : "=r"(resume_ctx.TPIDRPRW));
	resume_ctx.time = ksceKernelGetSystemTimeWide();

	ksceKernelDcacheCleanRange(&resume_ctx, sizeof(resume_ctx));

	lvl1_pt_va = get_lvl1_page_table_va();

	LOG("Level 1 page table virtual address: %p\n", lvl1_pt_va);
}

static void *hook_next(tai_hook_ref_t reference)
{
	struct _tai_hook_user *current = (void *)reference;
	struct _tai_hook_user *next = (void *)current->next;

	if (next)
		return next->func;
	return current->old;
}

/*
 * A DevKit whose CP board has a USB host attached (the mini-USB cable in and the
 * PC's driver bound) never finishes the standby: the CP told both DECI managers
 * that a host is connected, and on suspend they wait for that host to confirm a
 * temporary disconnect, which only Target Manager sends. DfMgr refuses sysevent
 * 0x402 with 0x80010010 unless ksceSysrootUseExternalStorage() (ScePower then
 * retries forever), and SDfMgr's suspend callback polls SDIO until the host
 * disconnects unless ksceSysrootIsManufacturingMode(), when it disconnects
 * itself. Answering 1 to those two imports, in those two modules
 * only, takes the no-host paths. Their other uses are the busy-process refusal
 * and the resume callbacks, which our payload replaces. The modules exist only
 * on DevKit/TestKit firmware, so a failed hook is not an error.
 * NIDs from the 3.65 modules' import tables.
 */
static tai_hook_ref_t deci_dfmgr_ref, deci_sdfmgr_ref;
static SceUID deci_dfmgr_hook_uid = -1, deci_sdfmgr_hook_uid = -1;

static int deci_answer_yes(void)
{
	return 1;
}

static void deci_hooks_install(void)
{
	deci_dfmgr_hook_uid = taiHookFunctionImportForKernel(KERNEL_PID, &deci_dfmgr_ref,
		"SceDeci4pDfMgr", 0x2ED7F97A /* SceSysrootForDriver */,
		0x55392965 /* ksceSysrootUseExternalStorage */, deci_answer_yes);
	deci_sdfmgr_hook_uid = taiHookFunctionImportForKernel(KERNEL_PID, &deci_sdfmgr_ref,
		"SceDeci4pSDfMgr", 0x3691DA45 /* SceSysrootForKernel */,
		0x55392965 /* ksceSysrootIsManufacturingMode */, deci_answer_yes);
	ksceKernelPrintf("[baremetal-loader] DECI host hooks dfmgr=0x%08X sdfmgr=0x%08X\n",
		deci_dfmgr_hook_uid, deci_sdfmgr_hook_uid);
}

static int ksceSysconResetDevice_hook_func(int type, int mode)
{
	LOG("ksceSysconResetDevice(0x%08X, 0x%08X)\n", type, mode);

	/*
	 * The Vita OS thinks it's about to poweroff, but we will instead
	 * setup the payload and trigger a soft reset.
	 */
	if (type == SCE_SYSCON_RESET_TYPE_POWEROFF) {
		ksceKernelPrintf("[baremetal-loader] intercepted poweroff reset mode=0x%08X\n", mode);
		setup_payload();
		type = SCE_SYSCON_RESET_TYPE_SOFT_RESET;
	}

	LOG("Resetting the device!\n");

	ksceKernelPleFlushRequest();
	ksceKernelL1DcacheCleanInvalidateAll();
	ksceKernelL1IcacheInvalidateEntireAllCore();

	return ((int (*)(int, int))hook_next(SceSyscon_ksceSysconResetDevice_ref))
		(type, mode);
}

static int ksceSysconSendCommand_hook_func(int cmd, void *buffer, unsigned int size)
{
	LOG("ksceSysconSendCommand(0x%08X, %p, 0x%08X)\n", cmd, buffer, size);

	/*
	 * Change the resume context to ours.
	 */
	if (cmd == SCE_SYSCON_CMD_RESET_DEVICE && size == 4) {
		ksceKernelPrintf("[baremetal-loader] injecting resume context pa=0x%08X\n",
			(unsigned int)resume_ctx_paddr);
		buffer = &resume_ctx_paddr;
	}

	return ((int (*)(int, void *, unsigned int))
		hook_next(SceSyscon_ksceSysconSendCommand_ref))(cmd, buffer, size);
}

static int kscePervasiveUartResetEnable_hook_func(int uart_bus)
{
	/*
	 * We want to keep the UART enabled...
	 */
	return 0;
}

/*
 * Returns ScePervasiveMisc vaddr, ScePower uses it to disable the UART
 * by writing 0x80000000 to the word 0x20 bytes past the return value.
 */
static void *ScePervasiveForDriver_81A155F1_hook_func(void)
{
	static unsigned int tmp[0x24 / 4];
	LOG("ScePervasiveForDriver_81A155F1()\n");
	return tmp;
}

/*
 * module_start is entered on the kernel stack of the caller's system call,
 * 4 KiB. SceIofilemgr runs a read on a spare stack when under 0x2000 bytes
 * are left and frees or allocates that one on the caller's, where it needs
 * about 0x550 bytes at the ksceIo call: the card reads under
 * android_handoff() had 0x334 (a kernel data abort below the stack, DevKit).
 */
#define LOADER_STACK 0x8000

struct start_args {
	SceSize argc;
	const void *args;
};

struct handoff_job {
	const char *dir;
	struct vita_handoff *h;
	int ret;
};

static int handoff_thread(SceSize args, void *argp)
{
	struct handoff_job *job = *(struct handoff_job **)argp;

	(void)args;
	job->ret = android_handoff(job->dir, job->h, VITA_HANDOFF_FIRMWARE_OFFSET);
	if (job->ret == 0)
		job->ret = android_firmware(job->dir, job->h);
	return 0;
}

/*
 * The handoff opens the card's raw device and ux0: files as the kernel process: the
 * caller's process may not open sdstor0: (a process that a boot script spawns before
 * the shell gets 0x80010002 on retail 3.60, a kernel thread the device).
 */
static int run_handoff(const char *dir, struct vita_handoff *h)
{
	struct handoff_job job = { dir, h, -1 }, *jp = &job;
	SceUID th = ksceKernelCreateThread("android_handoff", handoff_thread, 0x10000100,
					   LOADER_STACK, 0, 0, NULL);
	int ret;

	if (th < 0) {
		LOG("Android: cannot create the handoff thread: 0x%08X\n", th);
		return -1;
	}
	ret = ksceKernelStartThread(th, sizeof(jp), &jp);
	if (ret >= 0)
		ret = ksceKernelWaitThreadEnd(th, NULL, NULL);
	ksceKernelDeleteThread(th);
	if (ret < 0) {
		LOG("Android: handoff thread: 0x%08X\n", ret);
		return -1;
	}
	return job.ret;
}

static int loader_start(void *start_args)
{
	SceSize argc = ((struct start_args *)start_args)->argc;
	const void *args = ((struct start_args *)start_args)->args;
	int ret;
	SceUID payload_uid;
	SceUID kbl_param_uid;
	void *payload_vaddr;
	void *kbl_param_vaddr;
	SceKblParam *kbl_param;
	char payload_path[256];
	char android_dir[128] = "";

	kscePervasiveUartClockEnable(LOADER_UART);
	kscePervasiveUartResetDisable(LOADER_UART);

	ksceUartInit(LOADER_UART);

	LOG("Baremetal loader by xerpi\n");
	LOG("Stack: 0x%X bytes below 0x%08X\n", LOADER_STACK, (unsigned int)&ret);

	/*
	 * The module argument overrides PAYLOAD_PATH (tai_boot's eboot passes
	 * its own payload.bin): "payload\0" or, for Android, "payload\0dir\0"
	 * with dir the ux0 directory holding emmc.img and sdcard.
	 */
	strcpy(payload_path, PAYLOAD_PATH);
	if (argc > 1 && ((const char *)args)[argc - 1] == '\0') {
		const char *a = args;
		unsigned int len = strlen(a) + 1;

		if (len <= sizeof(payload_path))
			memcpy(payload_path, a, len);
		if (len < argc && argc - len <= sizeof(android_dir))
			memcpy(android_dir, a + len, argc - len);
	}

	/*
	 * Load the baremetal payload to physically contiguous memory. Android
	 * mode appends the handoff (handoff.h) at VITA_HANDOFF_OFFSET, Sony's firmware
	 * after it.
	 */
	ret = load_file_phycont(payload_path, android_dir[0] ? VITA_HANDOFF_OFFSET +
				VITA_HANDOFF_FIRMWARE_OFFSET + android_firmware_space() : 0,
				&payload_uid, &payload_vaddr, &payload_size);
	if (ret < 0) {
		LOG("Error loading %s: 0x%08X\n", payload_path, ret);
		return SCE_KERNEL_START_FAILED;
	}
	LOG("Payload: %s\n", payload_path);

	if (android_dir[0]) {
		struct vita_handoff *h = payload_vaddr + VITA_HANDOFF_OFFSET;

		if (payload_size > VITA_HANDOFF_OFFSET) {
			LOG("Payload is larger than 0x%X bytes\n", VITA_HANDOFF_OFFSET);
			ksceKernelFreeMemBlock(payload_uid);
			return SCE_KERNEL_START_FAILED;
		}
		if (run_handoff(android_dir, h) < 0) {
			ksceKernelFreeMemBlock(payload_uid);
			return SCE_KERNEL_START_FAILED;
		}
		payload_size = ALIGN(VITA_HANDOFF_OFFSET + h->size, 4);
		ksceKernelDcacheCleanRange(payload_vaddr, ALIGN(payload_size, 4096));
	}

	ksceKernelGetPaddr(payload_vaddr, &payload_load_paddr);

	LOG("Payload memory UID: 0x%08X\n", payload_uid);
	LOG("Payload load vaddr: 0x%08X\n", (unsigned int)payload_vaddr);
	LOG("Payload load paddr: 0x%08X\n", payload_load_paddr);
	LOG("Payload size: 0x%08X\n", payload_size);
	LOG("\n");

	/*
	 * Copy the KBL param to physically contiguous memory.
	 */
	kbl_param = ksceKernelSysrootGetKblParam();

	ret = alloc_phycont(kbl_param->size, 4096, &kbl_param_uid, &kbl_param_vaddr);
	if (ret < 0) {
		LOG("Error allocating memory for the KBL param 0x%08X\n", ret);
		ksceKernelFreeMemBlock(payload_uid);
		return SCE_KERNEL_START_FAILED;
	}

	ksceKernelDomainTextMemcpy(kbl_param_vaddr, kbl_param, kbl_param->size);

	ksceKernelGetPaddr(kbl_param_vaddr, &kbl_param_paddr);

	LOG("KBL param memory UID: 0x%08X\n", kbl_param_uid);
	LOG("KBL param vaddr: 0x%08X\n", (unsigned int)kbl_param_vaddr);
	LOG("KBL param paddr: 0x%08X\n", kbl_param_paddr);
	LOG("KBL param size: 0x%08X\n", kbl_param->size);
	LOG("\n");

	SceSyscon_ksceSysconResetDevice_hook_uid = taiHookFunctionExportForKernel(KERNEL_PID,
		&SceSyscon_ksceSysconResetDevice_ref, "SceSyscon", 0x60A35F64,
		0x8A95D35C, ksceSysconResetDevice_hook_func);

	SceSyscon_ksceSysconSendCommand_hook_uid = taiHookFunctionExportForKernel(KERNEL_PID,
		&SceSyscon_ksceSysconSendCommand_ref, "SceSyscon", 0x60A35F64,
		0xE26488B9, ksceSysconSendCommand_hook_func);

	SceLowio_kscePervasiveUartResetEnable_hook_uid = taiHookFunctionExportForKernel(KERNEL_PID,
		&SceLowio_kscePervasiveUartResetEnable_ref, "SceLowio", 0xE692C727,
		0x788B6C61, kscePervasiveUartResetEnable_hook_func);

	SceLowio_ScePervasiveForDriver_81A155F1_hook_uid = taiHookFunctionExportForKernel(KERNEL_PID,
		&SceLowio_ScePervasiveForDriver_81A155F1_ref, "SceLowio", 0xE692C727,
		0x81A155F1, ScePervasiveForDriver_81A155F1_hook_func);

	ksceKernelPrintf("[baremetal-loader] hook uids reset=0x%08X command=0x%08X "
		"uart=0x%08X misc=0x%08X\n",
		SceSyscon_ksceSysconResetDevice_hook_uid,
		SceSyscon_ksceSysconSendCommand_hook_uid,
		SceLowio_kscePervasiveUartResetEnable_hook_uid,
		SceLowio_ScePervasiveForDriver_81A155F1_hook_uid);

	if (SceSyscon_ksceSysconResetDevice_hook_uid < 0 ||
		SceSyscon_ksceSysconSendCommand_hook_uid < 0 ||
		SceLowio_kscePervasiveUartResetEnable_hook_uid < 0 ||
		SceLowio_ScePervasiveForDriver_81A155F1_hook_uid < 0) {
		ksceKernelPrintf("[baremetal-loader] refusing standby: required hook failed\n");
		if (SceLowio_ScePervasiveForDriver_81A155F1_hook_uid >= 0)
			taiHookReleaseForKernel(SceLowio_ScePervasiveForDriver_81A155F1_hook_uid,
				SceLowio_ScePervasiveForDriver_81A155F1_ref);
		if (SceLowio_kscePervasiveUartResetEnable_hook_uid >= 0)
			taiHookReleaseForKernel(SceLowio_kscePervasiveUartResetEnable_hook_uid,
				SceLowio_kscePervasiveUartResetEnable_ref);
		if (SceSyscon_ksceSysconSendCommand_hook_uid >= 0)
			taiHookReleaseForKernel(SceSyscon_ksceSysconSendCommand_hook_uid,
				SceSyscon_ksceSysconSendCommand_ref);
		if (SceSyscon_ksceSysconResetDevice_hook_uid >= 0)
			taiHookReleaseForKernel(SceSyscon_ksceSysconResetDevice_hook_uid,
				SceSyscon_ksceSysconResetDevice_ref);
		ksceKernelFreeMemBlock(kbl_param_uid);
		ksceKernelFreeMemBlock(payload_uid);
		return SCE_KERNEL_START_FAILED;
	}

	LOG("Hooks installed.\n");
	deci_hooks_install();

	ksceKernelGetPaddr(&resume_ctx, &resume_ctx_paddr);
	LOG("Resume context pa: 0x%08X\n", resume_ctx_paddr);

	LOG("Requesting standby...\n");
	ret = kscePowerRequestStandby();
	ksceKernelPrintf("[baremetal-loader] standby request returned 0x%08X\n", ret);

	return SCE_KERNEL_START_SUCCESS;
}

int module_start(SceSize argc, const void *args)
{
	struct start_args a = { argc, args };
	int ret = ksceKernelRunWithStack(LOADER_STACK, loader_start, &a);

	if (ret < 0) {
		ksceKernelPrintf("[baremetal-loader] no stack to run on: 0x%08X\n", ret);
		return SCE_KERNEL_START_FAILED;
	}
	return ret;
}

int module_stop(SceSize argc, const void *args)
{
	/*
	 * This is very important: it avoids the freeing
	 * of the resources allocated by the module.
	 */
	return SCE_KERNEL_STOP_CANCEL;
}

unsigned int *get_lvl1_page_table_va(void)
{
	uint32_t ttbcr;
	uint32_t ttbr0;
	uint32_t ttbcr_n;
	uint32_t lvl1_pt_pa;
	void *lvl1_pt_va;

	asm volatile(
		"mrc p15, 0, %0, c2, c0, 2\n\t"
		"mrc p15, 0, %1, c2, c0, 0\n\t"
		: "=r"(ttbcr), "=r"(ttbr0));

	ttbcr_n = ttbcr & 7;
	lvl1_pt_pa = ttbr0 & ~((1 << (14 - ttbcr_n)) - 1);

	if (!find_paddr(lvl1_pt_pa, (void *)0, 0xFFFFFFFF, &lvl1_pt_va))
		return NULL;

	return lvl1_pt_va;
}

int find_paddr(uint32_t paddr, const void *vaddr_start, unsigned int range, void **found_vaddr)
{
	const unsigned int step = 0x1000;
	void *vaddr = (void *)vaddr_start;
	const void *vaddr_end = vaddr_start + range;

	for (; vaddr < vaddr_end; vaddr += step) {
		uintptr_t cur_paddr;

		if (ksceKernelGetPaddr(vaddr, &cur_paddr) < 0)
			continue;

		if ((cur_paddr & ~(step - 1)) == (paddr & ~(step - 1))) {
			if (found_vaddr)
				*found_vaddr = vaddr;
			return 1;
		}
	}

	return 0;
}

int alloc_phycont(unsigned int size, unsigned int alignment, SceUID *uid, void **addr)
{
	int ret;
	SceUID mem_uid;
	void *mem_addr;

	SceKernelAllocMemBlockKernelOpt opt;
	memset(&opt, 0, sizeof(opt));
	opt.size = sizeof(opt);
	opt.attr = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_PHYCONT | SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT;
	opt.alignment = ALIGN(alignment, 0x1000);
	mem_uid = ksceKernelAllocMemBlock("phycont", 0x30808006, ALIGN(size, 0x1000), &opt);
	if (mem_uid < 0)
		return mem_uid;

	ret = ksceKernelGetMemBlockBase(mem_uid, &mem_addr);
	if (ret < 0) {
		ksceKernelFreeMemBlock(mem_uid);
		return ret;
	}

	if (uid)
		*uid = mem_uid;
	if (addr)
		*addr = mem_addr;

	return 0;
}

/* reserve: bytes to allocate at least, zeroed past the file */
int load_file_phycont(const char *path, unsigned int reserve, SceUID *uid, void **addr,
		      unsigned int *size)
{
	int ret;
	SceUID fd;
	SceUID mem_uid;
	void *mem_addr;
	unsigned int file_size;
	unsigned int aligned_size;

	fd = ksceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0)
		return fd;

	file_size = ksceIoLseek(fd, 0, SCE_SEEK_END);
	aligned_size = ALIGN(file_size > reserve ? file_size : reserve, 4096);

	ret = alloc_phycont(aligned_size, 4096, &mem_uid, &mem_addr);
	if (ret < 0) {
		ksceIoClose(fd);
		return ret;
	}
	memset(mem_addr, 0, aligned_size);

	ksceIoLseek(fd, 0, SCE_SEEK_SET);
	ksceIoRead(fd, mem_addr, file_size);

	ksceKernelDcacheCleanRange(mem_addr, aligned_size);
	ksceKernelIcacheInvalidateRange(mem_addr, aligned_size);

	ksceIoClose(fd);

	if (uid)
		*uid = mem_uid;
	if (addr)
		*addr = mem_addr;
	if (size)
		*size = file_size;

	return 0;
}

void loader_log(const char *fmt, ...)
{
	char buffer[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buffer, sizeof(buffer), fmt, ap);
	va_end(ap);
	uart_print(buffer);
}

static void uart_print(const char *str)
{
	while (*str) {
		ksceUartWrite(LOADER_UART, *str);
		if (*str == '\n')
			ksceUartWrite(LOADER_UART, '\r');
		str++;
	}
}
