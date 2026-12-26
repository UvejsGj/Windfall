// User-mode callback test only. This translation unit deliberately uses
// the Windows SDK, separate from the WDK headers in radio-driver-tests.c.
#if defined(_KERNEL_MODE) || !defined(WF_RADIO_HOST_TEST)
#error Not a driver source.
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include "renewal-thread.h"

static SRWLOCK packet = SRWLOCK_INIT;
static __declspec(thread) int ownsPacket;
static HANDLE entered, resume, finished;
static PTP_WORK work;
static void (*callback)(void);

static void Wait(HANDLE event)
{
    // A test blocked by a held packet lock must fail instead of hanging CI.
    if (!event || WaitForSingleObject(event, 15000) != WAIT_OBJECT_0) abort();
}

void TestPacketLock(int acquire)
{
    if (!!acquire == ownsPacket) abort();
    if (acquire) AcquireSRWLockExclusive(&packet);
    ownsPacket = !!acquire;
    if (!acquire) ReleaseSRWLockExclusive(&packet);
}

static VOID CALLBACK Run(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WORK item)
{
    (void)instance;
    (void)context;
    if (item != work || !callback) abort();
    callback();
    if (ownsPacket || !SetEvent(finished)) abort();
}

void TestRenewLaunch(void (*run)(void))
{
    if (work || ownsPacket || !run) abort();
    callback = run;
    entered = CreateEventW(NULL, FALSE, FALSE, NULL);
    resume = CreateEventW(NULL, FALSE, FALSE, NULL);
    finished = CreateEventW(NULL, FALSE, FALSE, NULL);
    work = CreateThreadpoolWork(Run, NULL, NULL);
    if (!work || !entered || !resume || !finished) abort();
    SubmitThreadpoolWork(work);
    Wait(entered);
}

void TestRenewPause(void)
{
    if (ownsPacket || !work || !SetEvent(entered)) abort();
    Wait(resume);
}

int TestRenewJoin(void)
{
    if (ownsPacket) abort();
    if (!work) return 0;
    if (!SetEvent(resume)) abort();
    Wait(finished);
    WaitForThreadpoolWorkCallbacks(work, FALSE);
    CloseThreadpoolWork(work);
    if (!CloseHandle(entered) || !CloseHandle(resume) || !CloseHandle(finished)) abort();
    entered = resume = finished = NULL;
    work = NULL;
    callback = NULL;
    return 1;
}
