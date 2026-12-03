#include <dirent.h>
#include <stdio.h>
#include <string.h>

#include "console.h"
#include "ftp.h"
#include <errno.h>
#include <stdalign.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdlib.h>
#include <unistd.h>

// only for mkdir, used when creating the "logs" directory
#include <sys/stat.h>

#include <switch.h>

#include "util.h"

#include "minIni.h"

#define HEAP_SIZE 0xA7000

// We aren't an applet.
u32 __nx_applet_type = AppletType_None;
// We're a sysmodule and don't need multithreaded FS. Use 1 session instead of default 3.
u32 __nx_fs_num_sessions = 1;

// psc:m sleep/wake subscription: the stack kills our sockets during sleep, so restart on wake
static Result psc_rc;
static PscPmModule psc_module;
static Thread psc_thread;
alignas(0x1000) static u8 psc_stack[0x1000];
static bool woke = false;

static void psc_poller(void* arg)
{
    (void)arg;
    PscPmState state;
    u32 flags;
    while (R_SUCCEEDED(eventWait(&psc_module.event, UINT64_MAX)))
    {
        if (R_FAILED(pscPmModuleGetRequest(&psc_module, &state, &flags)))
            continue;
        if (state == PscPmState_Awake)
            __atomic_store_n(&woke, true, __ATOMIC_SEQ_CST);
        /* acknowledge at once: an unacknowledged request stalls the console's sleep */
        pscPmModuleAcknowledge(&psc_module, state);
    }
    pscPmModuleFinalize(&psc_module);
}

static void psc_init(void)
{
    if (R_SUCCEEDED(psc_rc))
        /* 0x4654 ('FT'): 0x7E is taken by sys-con and others, and psc refuses duplicates */
        psc_rc = pscmGetPmModule(&psc_module, (PscPmModuleId)0x4654, NULL, 0, true);
    if (R_FAILED(psc_rc))
        goto fail;
    psc_rc = threadCreate(&psc_thread, psc_poller, NULL, psc_stack, sizeof(psc_stack), 0x2C, -2);
    if (R_SUCCEEDED(psc_rc) && R_FAILED(psc_rc = threadStart(&psc_thread)))
        threadClose(&psc_thread);
    if (R_SUCCEEDED(psc_rc))
        return;
    /* nobody would acknowledge sleep requests: unregister */
    pscPmModuleFinalize(&psc_module);
    pscPmModuleClose(&psc_module);
fail:
    console_print("psc: 0x%X, no restart on wake\n", psc_rc);
}

// setup a fake heap
char fake_heap[HEAP_SIZE];

// we override libnx internals to do a minimal init
void __libnx_initheap(void)
{
    extern char* fake_heap_start;
    extern char* fake_heap_end;

    // setup newlib fake heap
    fake_heap_start = fake_heap;
    fake_heap_end = fake_heap + HEAP_SIZE;
}

void __appInit(void)
{
    R_ASSERT(smInitialize());
    R_ASSERT(fsInitialize());
    R_ASSERT(fsdevMountSdmc());
    R_ASSERT(timeInitialize());
    R_ASSERT(hidInitialize());
    R_ASSERT(hidsysInitialize());
    R_ASSERT(setsysInitialize());
    SetSysFirmwareVersion fw;
    if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)))
        hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
    setsysExit();

    static const SocketInitConfig socketInitConfig = {
        .tcp_tx_buf_size = 0x800,
        .tcp_rx_buf_size = 0x800,
        .tcp_tx_buf_max_size = 0x25000,
        .tcp_rx_buf_max_size = 0x25000,

        //We don't use UDP, set all UDP buffers to 0
        .udp_tx_buf_size = 0,
        .udp_rx_buf_size = 0,

        .sb_efficiency = 1,
    };
    R_ASSERT(socketInitialize(&socketInitConfig));
    psc_rc = pscmInitialize(); /* optional: the accept/poll checks still restart without it */
    smExit();
}

void __appExit(void)
{
    socketExit();
    hidsysExit();
    hidExit();
    timeExit();
    fsdevUnmountAll();
    fsExit();
    smInitialize();
    spsmInitialize();
    spsmShutdown(true);
}

static loop_status_t loop(loop_status_t (*callback)(void))
{
    loop_status_t status = LOOP_CONTINUE;

    while (true)
    {
        svcSleepThread(1e+7);
        status = callback();
        console_render();
        if (status != LOOP_CONTINUE)
            return status;
        if (isPaused())
            return LOOP_RESTART;
        if (__atomic_exchange_n(&woke, false, __ATOMIC_SEQ_CST))
        {
            console_print("woke from sleep, restarting\n");
            return LOOP_RESTART;
        }
    }
    return LOOP_EXIT;
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    FILE* should_log_file = fopen("/config/sys-ftpd/logs/ftpd_log_enabled", "r");
    if (should_log_file != NULL)
    {
        should_log = true;
        fclose(should_log_file);

        mkdir("/config/sys-ftpd/logs", 0700);
        unlink("/config/sys-ftpd/logs/ftpd.log");
    }

    char buffer[100];
    ini_gets("Pause", "disabled:", "0", buffer, 100, CONFIGPATH);

    initPads();
    psc_init();

    //Checks if pausing is disabled in the config file, in which case it skips the entire pause initialization
    if (strncmp(buffer, "1", 4) != 0)
    {
        Result rc = pauseInit();
        if (R_FAILED(rc))
            fatalThrow(rc);
    }

    loop_status_t status = LOOP_RESTART;

    ftp_pre_init();
    while (status == LOOP_RESTART)
    {
        while (isPaused())
        {
            svcSleepThread(1e+9);
        }

        /* initialize ftp subsystem; a wake before this needs no second restart */
        __atomic_store_n(&woke, false, __ATOMIC_SEQ_CST);
        if (ftp_init() == 0)
        {
            /* ftp loop */
            status = loop(ftp_loop);

            /* done with ftp */
            ftp_exit();
        }
        else
            status = LOOP_RESTART; /* the network may still be coming back after a wake */

        /* pace restarts, so a stack that keeps failing does not spin */
        if (status == LOOP_RESTART)
            svcSleepThread(1e+9);
    }
    ftp_post_exit();

    pauseExit();

    return 0;
}
