/*
 * Bare-metal boot: starts the takeover loader on launch, with no UI.
 *
 * The loader (baremetal-loader.skprx) hooks the Syscon reset, requests
 * standby from module_start and resumes into the payload, here the
 * payload.bin shipped in this VPK.  Launching the title, e.g. from Target
 * Manager, is the only input the takeover needs.
 *
 * Built with ANDROID_DIR (BAREMETAL_ANDROID_DIR), the directory follows the
 * payload path in the module arguments and the loader hands the payload
 * the memory card extents of <dir>/emmc.img (or the files <dir>/emmc.parts
 * names) and <dir>/sdcard; Android sparse images among them are mapped in place.
 *
 * Built with RESULTS_SIZE as well (a probe), <dir>/results.bin is created
 * fresh before the takeover: RESULTS_SIZE bytes, "PSP2PROBE-EMPTY" at the
 * start, which a bare-metal payload can check before writing results there.
 * A results.bin the payload wrote becomes results-last.bin first.
 *
 * Built with HOST0_DIR (BAREMETAL_HOST0_DIR), the eboot is launched by path from the host's
 * host0: (LOADP takes host0:, ux0:data/ and sd0: paths) and first copies the loader and
 * payload.bin from HOST0_DIR into ux0:data/TITLE_ID/: kernel modules cannot be
 * loaded from host0: directly. No package is installed.
 */
#include <string.h>

#include <psp2/kernel/clib.h>
#include <psp2/kernel/error.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/vshbridge.h>
#include <taihen.h>

#if defined(APP_DIR)
#elif defined(HOST0_DIR)
#define APP_DIR "ux0:data/" TITLE_ID "/"
#else
#define APP_DIR "ux0:app/" TITLE_ID "/"
#endif
#define PAYLOAD APP_DIR "payload.bin"
#ifdef ANDROID_DIR
#define LOADER_ARGS PAYLOAD "\0" ANDROID_DIR
#else
#define LOADER_ARGS PAYLOAD
#endif

#ifdef RESULTS_SIZE
#define RESULTS ANDROID_DIR "/results.bin"
#define RESULTS_LAST ANDROID_DIR "/results-last.bin"
#define RESULTS_EMPTY "PSP2PROBE-EMPTY"

static char block[64 * 1024];

static int prepare_results(void)
{
    SceUID fd = sceIoOpen(RESULTS, SCE_O_RDONLY, 0);
    int n, written = 0;

    if (fd >= 0) {
        n = sceIoRead(fd, block, sizeof(RESULTS_EMPTY));
        sceIoClose(fd);
        if (n == sizeof(RESULTS_EMPTY) && memcmp(block, RESULTS_EMPTY, n)) {
            sceIoRemove(RESULTS_LAST);
            sceIoRename(RESULTS, RESULTS_LAST);
        }
    }
    sceIoMkdir(ANDROID_DIR, 0777);
    fd = sceIoOpen(RESULTS, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0)
        return fd;
    memset(block, 0, sizeof(block));
    memcpy(block, RESULTS_EMPTY, sizeof(RESULTS_EMPTY));
    while (written < RESULTS_SIZE) {
        int chunk = RESULTS_SIZE - written < (int)sizeof(block) ? RESULTS_SIZE - written
                                                                 : (int)sizeof(block);

        n = sceIoWrite(fd, block, chunk);
        if (n != chunk) {
            sceIoClose(fd);
            return n < 0 ? n : -1;
        }
        memset(block, 0, sizeof(RESULTS_EMPTY));
        written += n;
    }
    n = sceIoSyncByFd(fd, 0);
    sceIoClose(fd);
    return n;
}
#endif

#ifdef HOST0_DIR
static char copy_block[64 * 1024];

/* HOST0_DIR/name to APP_DIR/name. Returns the bytes copied or a negative error. */
static int copy_from_host0(const char *name)
{
    char from[128], to[128];
    SceUID in, out;
    int n, total = 0;

    sceClibSnprintf(from, sizeof(from), "%s/%s", HOST0_DIR, name);
    sceClibSnprintf(to, sizeof(to), "%s%s", APP_DIR, name);
    in = sceIoOpen(from, SCE_O_RDONLY, 0);
    if (in < 0)
        return in;
    out = sceIoOpen(to, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (out < 0) {
        sceIoClose(in);
        return out;
    }
    while ((n = sceIoRead(in, copy_block, sizeof(copy_block))) > 0) {
        if (sceIoWrite(out, copy_block, n) != n) {
            total = -1;
            break;
        }
        total += n;
    }
    if (n < 0)
        total = n;
    sceIoClose(in);
    if (total >= 0 && sceIoSyncByFd(out, 0) < 0)
        total = -1;
    sceIoClose(out);
    return total;
}
#endif

int main(void)
{
    /* The loader linked against the booted firmware's kernel library NIDs: 3.63 renamed some. */
    SceKernelSystemSwVersion fw = { .size = sizeof(fw) };
    const char *loader, *fallback;
    SceUID module;

#ifdef RESULTS_SIZE
    int ret = prepare_results();

    sceClibPrintf("[bmboot] %s: 0x%08X\n", RESULTS, (unsigned)ret);
    if (ret < 0) {
        sceKernelExitProcess(0);
        return 0;
    }
#endif

#ifdef HOST0_DIR
    {
        static const char *const files[] = {"baremetal-loader.skprx", "baremetal-loader_363.skprx",
                                            "payload.bin"};

        sceIoMkdir(APP_DIR, 0777);
        for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
            int copied = copy_from_host0(files[i]);

            sceClibPrintf("[bmboot] %s/%s -> %s: %d\n", HOST0_DIR, files[i], APP_DIR, copied);
            if (copied <= 0) {
                sceKernelExitProcess(0);
                return 0;
            }
        }
    }
#endif

    /* Prefer the real (unspoofed) firmware version so HENkaku version spoofing
     * (e.g. 3.60 spoofed to 3.74) does not pick the wrong kernel NID table. */
    module = _vshSblGetSystemSwVersion(&fw);
    if (module < 0)
        module = sceKernelGetSystemSwVersion(&fw);
    if (module < 0) {
        sceClibPrintf("[bmboot] firmware version: 0x%08X\n", (unsigned)module);
        sceKernelExitProcess(0);
        return 0;
    }
    if (fw.version >= 0x03630000) {
        loader = APP_DIR "baremetal-loader_363.skprx";
        fallback = APP_DIR "baremetal-loader.skprx";
    } else {
        loader = APP_DIR "baremetal-loader.skprx";
        fallback = APP_DIR "baremetal-loader_363.skprx";
    }

    /* A loader that refuses to boot returns START_FAILED; the reason is in its log. */
    module = taiLoadStartKernelModule(loader, sizeof(LOADER_ARGS), LOADER_ARGS, 0);
    sceClibPrintf("[bmboot] %s: 0x%08X\n", loader, (unsigned)module);
    if (module == (SceUID)SCE_KERNEL_ERROR_MODULEMGR_NO_LIB ||
        module == (SceUID)SCE_KERNEL_ERROR_MODULEMGR_NO_FUNC_NID ||
        module == (SceUID)SCE_KERNEL_ERROR_MODULEMGR_NO_VAR_NID ||
        module == (SceUID)SCE_KERNEL_ERROR_MODULEMGR_ELINK ||
        module == (SceUID)SCE_KERNEL_ERROR_LIBRARYDB_NO_LIB) {
        module = taiLoadStartKernelModule(fallback, sizeof(LOADER_ARGS), LOADER_ARGS, 0);
        sceClibPrintf("[bmboot] %s: 0x%08X\n", fallback, (unsigned)module);
    }
    /* On success the console is on its way into standby and the payload. */
    sceKernelExitProcess(0);
    return 0;
}
