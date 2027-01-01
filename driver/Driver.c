/*
 * vcawf.sys - Intel VCA 2 host driver for Windows.
 *
 * This driver deliberately does very little: it maps BARs, owns the DMA
 * enabler, forwards doorbell interrupts and drives the GPIO reset block.
 * All protocol logic (PLX init, A-LUT, LBP, virtio) lives in user mode.
 *
 * License: GPL-2.0-only
 */
#include "Device.h"

const GUID GUID_DEVINTERFACE_VCAWF = {
    0x7c4f2b18, 0x6a3e, 0x4d7f,
    { 0x9b, 0x52, 0x1e, 0x8c, 0x0d, 0x5a, 0x4f, 0x21 }
};

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, VcawfEvtDeviceAdd);
    config.DriverPoolTag = VCAWF_POOL_TAG;

    return WdfDriverCreate(DriverObject, RegistryPath,
                           WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS
VcawfEvtDeviceAdd(
    _In_ WDFDRIVER       Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
    )
{
    NTSTATUS status;
    WDFDEVICE device;
    PVCAWF_DEVICE_CONTEXT ctx;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_OBJECT_ATTRIBUTES fileAttributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES childAttributes;

    UNREFERENCED_PARAMETER(Driver);

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);
    WdfDeviceInitSetExclusive(DeviceInit, FALSE);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = VcawfEvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = VcawfEvtDeviceReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttributes, VCAWF_FILE_CONTEXT);
    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig,
                               VcawfEvtFileCreate,
                               VcawfEvtFileCleanup,
                               WDF_NO_EVENT_CALLBACK);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileConfig, &fileAttributes);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, VCAWF_DEVICE_CONTEXT);
    /*
     * The context cleanup must run while the BARs are still valid pointers to
     * check, and DpBuffer is parented to the device, so EvtCleanupCallback is
     * the right hook.  Note that EvtDestroyCallback would run after WDF has
     * already torn down the children.
     */
    attributes.EvtCleanupCallback = VcawfEvtDeviceContextCleanup;

    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = VcawfGetDeviceContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    ctx->NodeIndex = 0xFFFFFFFFu;
    ctx->Role = VcaRoleUnknown;
    ctx->NextDmaId = 1;
    KeInitializeEvent(&ctx->IrqEvent, NotificationEvent, FALSE);
    InitializeListHead(&ctx->DmaList);
    InitializeListHead(&ctx->DpMappings);
    ctx->DpRefCount = 0;
    ctx->DpGone = FALSE;

    WDF_OBJECT_ATTRIBUTES_INIT(&childAttributes);
    childAttributes.ParentObject = device;

    status = WdfWaitLockCreate(&childAttributes, &ctx->DmaLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfWaitLockCreate(&childAttributes, &ctx->GpioLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfWaitLockCreate(&childAttributes, &ctx->DpLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfWaitLockCreate(&childAttributes, &ctx->StateLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_VCAWF, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = VcawfEvtIoDeviceControl;
    queueConfig.PowerManaged = WdfFalse;

    return WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

VOID
VcawfEvtFileCreate(
    _In_ WDFDEVICE     Device,
    _In_ WDFREQUEST    Request,
    _In_ WDFFILEOBJECT FileObject
    )
{
    NTSTATUS status;
    PVCAWF_FILE_CONTEXT fileCtx = VcawfGetFileContext(FileObject);
    WDF_OBJECT_ATTRIBUTES attributes;

    RtlZeroMemory(fileCtx, sizeof(*fileCtx));
    InitializeListHead(&fileCtx->BarMappings);
    fileCtx->Device = VcawfGetDeviceContext(Device);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = FileObject;
    status = WdfWaitLockCreate(&attributes, &fileCtx->Lock);
    if (!NT_SUCCESS(status)) {
        /* A handle without a lock must never reach the IOCTL handlers. */
        fileCtx->Device = NULL;
        WdfRequestComplete(Request, status);
        return;
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/*
 * Per-handle teardown.  Everything owned by this handle goes away here: BAR
 * mappings, DMA buffers, and the references this handle put on the device
 * page.  ReleaseHardware cannot do this job because a handle may outlive the
 * device's hardware resources.
 */
VOID
VcawfEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject
    )
{
    PVCAWF_FILE_CONTEXT fileCtx = VcawfGetFileContext(FileObject);
    PVCAWF_DEVICE_CONTEXT ctx = fileCtx->Device;
    PVCAWF_BAR_MAPPING mapping;
    PLIST_ENTRY entry;

    /*
     * A lock creation failure in EvtFileCreate leaves Device NULL and the
     * handle unusable; nothing was ever mapped through it.  Bail before
     * touching fileCtx->Lock, which is the object that failed to exist.
     */
    if (ctx == NULL) {
        return;
    }

    /*
     * Serialise against a MAP_BAR still in flight on this handle.  The default
     * queue dispatches in parallel, so cleanup can run on one thread while
     * another is inside VcawfHandleMapBar appending to this very list.
     * Walking it unlocked corrupts the LIST_ENTRY links, and those links sit
     * in non-paged pool next to other allocations -- which is how this
     * surfaced as CORRUPT_MODULELIST_AV rather than as anything naming the
     * driver.  DpMappings and DmaList below are both taken under their own
     * lock; this loop was the only one that was not.
     */
    WdfWaitLockAcquire(fileCtx->Lock, NULL);
    while ((entry = RemoveHeadList(&fileCtx->BarMappings)) != &fileCtx->BarMappings) {
        mapping = CONTAINING_RECORD(entry, VCAWF_BAR_MAPPING, List);
        if (mapping->UserVa != NULL) {
            MmUnmapLockedPages(mapping->UserVa, mapping->Mdl);
        }
        if (mapping->Mdl != NULL) {
            IoFreeMdl(mapping->Mdl);
        }
        ExFreePoolWithTag(mapping, VCAWF_POOL_TAG);
    }
    WdfWaitLockRelease(fileCtx->Lock);

    /*
     * Drop this handle's device-page mappings and release the references they
     * hold.  The unmap has to happen before the release: once the count hits
     * zero the page can be deleted, and an unmapped MDL over deleted memory
     * would fault in MmUnmapLockedPages.
     */
    for (;;) {
        PVCAWF_DP_MAPPING found = NULL;

        WdfWaitLockAcquire(ctx->DpLock, NULL);
        for (entry = ctx->DpMappings.Flink; entry != &ctx->DpMappings;
             entry = entry->Flink) {
            PVCAWF_DP_MAPPING m = CONTAINING_RECORD(entry, VCAWF_DP_MAPPING, List);
            if (m->Owner == fileCtx) {
                found = m;
                RemoveEntryList(entry);
                break;
            }
        }
        WdfWaitLockRelease(ctx->DpLock);

        if (found == NULL) {
            break;
        }

        if (found->UserVa != NULL) {
            MmUnmapLockedPages(found->UserVa, found->Mdl);
        }
        if (found->Mdl != NULL) {
            IoFreeMdl(found->Mdl);
        }
        ExFreePoolWithTag(found, VCAWF_POOL_TAG);
        VcawfDpRelease(ctx);
    }

    /* DMA buffers allocated through this handle follow it out. */
    WdfWaitLockAcquire(ctx->DmaLock, NULL);
    entry = ctx->DmaList.Flink;
    while (entry != &ctx->DmaList) {
        PVCAWF_DMA_ENTRY dma = CONTAINING_RECORD(entry, VCAWF_DMA_ENTRY, List);
        PLIST_ENTRY next = entry->Flink;

        if (dma->Owner == fileCtx) {
            RemoveEntryList(entry);
            if (dma->UserVa != NULL && dma->UserMdl != NULL) {
                MmUnmapLockedPages(dma->UserVa, dma->UserMdl);
            }
            if (dma->UserMdl != NULL) {
                IoFreeMdl(dma->UserMdl);
            }
            if (dma->CommonBuffer != NULL) {
                WdfObjectDelete(dma->CommonBuffer);
            }
            ExFreePoolWithTag(dma, VCAWF_POOL_TAG);
        }
        entry = next;
    }
    WdfWaitLockRelease(ctx->DmaLock);
}
