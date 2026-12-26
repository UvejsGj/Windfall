// Passive, serialized post-ALIVE checks. Included only by the KMDF owner.
#pragma once
#include <bcrypt.h>

static int Pinned(const unsigned char *data, ULONG size, const char *hex)
{
    static const char digits[] = "0123456789ABCDEF";
    UCHAR digest[32];
    if (!NT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, (PUCHAR)data,
                                size, digest, sizeof(digest)))) return 0;
    for (unsigned i = 0; i < sizeof(digest); ++i)
        if (hex[i*2] != digits[digest[i] >> 4] || hex[i*2+1] != digits[digest[i] & 15]) return 0;
    return 1;
}

// Do this before creating a device or acquiring a BAR. Startup rechecks
// the private firmware copy. Calibration rechecks the private PNVM copy.
static NTSTATUS CheckSource(const WF_RADIO_SOURCE *s, WF_IMAGE *image)
{
    if (!s || !s->issue || !s->read || !s->channels || !s->image || !s->pnvm ||
        !s->attach || !s->detach || s->imageBytes != WF_UCODE_SIZE || s->pnvmBytes != WF_PNVM_SIZE)
        return STATUS_INVALID_PARAMETER;
    if (!Pinned(s->image, WF_UCODE_SIZE, WF_UCODE_SHA256) ||
        !Pinned(s->pnvm, WF_PNVM_SIZE, WF_PNVM_SHA256)) return STATUS_INVALID_IMAGE_HASH;
    WF_PNVM profiles;
    if (!WfParseImage(s->image, s->imageBytes, image) || !WfRadioFixture(image) ||
        !image->resetHandshake || !image->fragmentedPnvm ||
        !WfParsePnvm(s->pnvm, s->pnvmBytes, image, &profiles))
        return STATUS_REVISION_MISMATCH;
    return STATUS_SUCCESS;
}

#define WF_RADIO_TIMEOUT_MS 2000u
#define WF_RADIO_PAGES 8u

// Never reuse a token after resume or replacement within the loaded image.
static volatile LONG64 lastRequest;
static WF_PNVM_ID NextRequest(void)
{
    LONG64 old;
    do {
        old = InterlockedCompareExchange64(&lastRequest, 0, 0);
        if (old == MAXLONGLONG) return 0;
    } while (InterlockedCompareExchange64(&lastRequest, old + 1, old) != old);
    return (WF_PNVM_ID)(old + 1);
}

static NTSTATUS Sample(WF_OWNER *o, ULONGLONG start, ULONGLONG *sample)
{
    ULONGLONG now = KeQueryInterruptTime();
    if (Lost(o)) return STATUS_DEVICE_REMOVED;
    if (now < *sample || now - start >= WF_RADIO_TIMEOUT_MS * 10000ULL)
        return STATUS_IO_TIMEOUT;
    *sample = now;
    return STATUS_SUCCESS;
}

static NTSTATUS CheckRadio(WF_OWNER *o, const WF_REPORT *chip, const WF_ALIVE *alive)
{
    const WF_RADIO_SOURCE *s = &o->source;
    WF_RADIO_SCRATCH *scratch = o->scratch;
    if (Lost(o)) return STATUS_DEVICE_REMOVED;
    RtlCopyMemory(scratch->pnvm, s->pnvm, WF_PNVM_SIZE);
    if (!Pinned(scratch->pnvm, WF_PNVM_SIZE, WF_PNVM_SHA256)) return STATUS_INVALID_IMAGE_HASH;
    // The offline inspector can compare SOF declarations. Do not relax
    // the controller's stricter SO/GF check in the integrated path.
    WF_PNVM profiles;
    WF_PROFILE_COPY layout;
    if (!WfTypeMatch(chip, &o->info) ||
        !WfParsePnvm(scratch->pnvm, WF_PNVM_SIZE, &o->info, &profiles) ||
        !WfFindProfile(chip, &o->info, &profiles, alive->sku) ||
        !WfCopyProfile(scratch->pnvm, WF_PNVM_SIZE, &o->info, alive->sku,
                       scratch->profile, sizeof(scratch->profile), &layout))
        return STATUS_REVISION_MISMATCH;

    WF_PNVM_ID request = NextRequest(), fence = 0, last = 0;
    ULONGLONG start = KeQueryInterruptTime(), sample = start;
    ULONGLONG deadline = start + WF_RADIO_TIMEOUT_MS * 10000ULL;
    if (!request || deadline <= start || o->boot == ~0ULL ||
        !WfPnvmArm(&o->wait, ++o->boot, request, 0, WF_RADIO_TIMEOUT_MS))
        return STATUS_INVALID_DEVICE_STATE;
    if (Lost(o)) return STATUS_DEVICE_REMOVED;
    // Only exact synchronous success is valid, including for the reads.
    if (s->issue(o->device, request, deadline, scratch->profile, layout, &fence) != STATUS_SUCCESS ||
        fence == ~0ULL) return STATUS_DEVICE_PROTOCOL_ERROR;
    for (unsigned i = 0; i < WF_RADIO_PAGES; ++i) {
        NTSTATUS status = Sample(o, start, &sample);
        if (!NT_SUCCESS(status)) return status;
        RtlZeroMemory(&scratch->page, sizeof(scratch->page));
        if (s->read(o->device, deadline, &scratch->page) != STATUS_SUCCESS)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        status = Sample(o, start, &sample);
        if (!NT_SUCCESS(status)) return status;
        WF_PNVM_RESULT result = WfRadioPage(&scratch->page, fence, &last, &o->wait,
                                           (unsigned)((sample - start) / 10000));
        if (result == WfPnvmStale) continue;
        status = Sample(o, start, &sample);
        if (!NT_SUCCESS(status)) return status;
        if (result != WfPnvmPending ||
            WfPnvmDispatch(&o->wait, request, (unsigned)((sample - start) / 10000)) != WfPnvmComplete)
            return STATUS_DEVICE_PROTOCOL_ERROR;

        WF_RADIO_CHANNEL *c = &scratch->channel;
        if (s->channels(o->device, request, deadline, c) != STATUS_SUCCESS)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        status = Sample(o, start, &sample);
        if (!NT_SUCCESS(status)) return status;
        WF_CHANNEL_REPORT report;
        if (c->owner != request || !WfInspectChannel6(c->nvm, c->nvmBytes, c->mcc, c->mccBytes, &report)
            || WfChannelWarnings(&report)) return STATUS_DEVICE_CONFIGURATION_ERROR;
        return STATUS_SUCCESS; // software packet setup only
    }
    return STATUS_IO_TIMEOUT;
}
