/*
 * COPYRIGHT:   See COPYING in the top level directory
 * PROJECT:     ReactOS NDIS User I/O driver
 * FILE:        readwrite.c
 * PURPOSE:     Handles IRP_MJ_READ and IRP_MJ_WRITE
 * PROGRAMMERS: Cameron Gutman (cameron.gutman@reactos.org)
 */

#include "ndisuio.h"

#define NDEBUG
#include <debug.h>

/*
 * Reads complete at once if a packet is queued, otherwise the IRP waits on
 * the PendingReadList of the adapter until NduReceive queues one. This makes
 * overlapped reads (as wpa_supplicant uses them) return ERROR_IO_PENDING
 * instead of blocking the calling thread.
 *
 * The PendingReadList is protected by the cancel spin lock: a cancel routine
 * runs with it held, so while it is held, no IRP on the list is being
 * cancelled. Lock order: cancel spin lock, then the adapter spin lock.
 */

static
VOID
CompleteReadWithPacket(PIRP Irp,
                       PNDISUIO_PACKET_ENTRY PacketEntry)
{
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG BytesCopied;

    /* Find the right amount of bytes to copy */
    BytesCopied = PacketEntry->PacketLength;
    if (BytesCopied > IrpSp->Parameters.Read.Length)
        BytesCopied = IrpSp->Parameters.Read.Length;

    /* Copy the packet into the system buffer, the I/O manager copies it out */
    if (BytesCopied != 0)
    {
        RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer,
                      &PacketEntry->PacketData[0],
                      BytesCopied);
    }

    /* Free the packet entry */
    ExFreePool(PacketEntry);

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = BytesCopied;
    IoCompleteRequest(Irp, IO_NETWORK_INCREMENT);
}

static
VOID
NTAPI
ReadIrpCancel(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    /* Called with the cancel spin lock held, take the IRP off the list */
    RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
    IoReleaseCancelSpinLock(Irp->CancelIrql);

    Irp->IoStatus.Status = STATUS_CANCELLED;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
}

/* Hands queued packets to waiting reads */
VOID
NduServicePendingReads(PNDISUIO_ADAPTER_CONTEXT AdapterContext)
{
    PNDISUIO_PACKET_ENTRY PacketEntry;
    PLIST_ENTRY ListEntry;
    KIRQL OldCancelIrql;
    PIRP Irp;

    for (;;)
    {
        IoAcquireCancelSpinLock(&OldCancelIrql);
        if (IsListEmpty(&AdapterContext->PendingReadList))
        {
            IoReleaseCancelSpinLock(OldCancelIrql);
            return;
        }

        KeAcquireSpinLockAtDpcLevel(&AdapterContext->Spinlock);
        if (IsListEmpty(&AdapterContext->PacketList))
        {
            KeReleaseSpinLockFromDpcLevel(&AdapterContext->Spinlock);
            IoReleaseCancelSpinLock(OldCancelIrql);
            return;
        }
        ListEntry = RemoveHeadList(&AdapterContext->PacketList);
        PacketEntry = CONTAINING_RECORD(ListEntry, NDISUIO_PACKET_ENTRY, ListEntry);
        KeReleaseSpinLockFromDpcLevel(&AdapterContext->Spinlock);

        /* No cancel routine runs for it while we hold the cancel spin lock */
        ListEntry = RemoveHeadList(&AdapterContext->PendingReadList);
        Irp = CONTAINING_RECORD(ListEntry, IRP, Tail.Overlay.ListEntry);
        IoSetCancelRoutine(Irp, NULL);
        IoReleaseCancelSpinLock(OldCancelIrql);

        CompleteReadWithPacket(Irp, PacketEntry);
    }
}

/* Cancels the waiting reads of a file object, or all of them */
VOID
NduCancelPendingReads(PNDISUIO_ADAPTER_CONTEXT AdapterContext,
                      PFILE_OBJECT FileObject)
{
    PLIST_ENTRY CurrentEntry, NextEntry;
    LIST_ENTRY CancelList;
    KIRQL OldCancelIrql;
    PIRP Irp;

    InitializeListHead(&CancelList);

    IoAcquireCancelSpinLock(&OldCancelIrql);
    CurrentEntry = AdapterContext->PendingReadList.Flink;
    while (CurrentEntry != &AdapterContext->PendingReadList)
    {
        NextEntry = CurrentEntry->Flink;
        Irp = CONTAINING_RECORD(CurrentEntry, IRP, Tail.Overlay.ListEntry);
        if (FileObject == NULL ||
            IoGetCurrentIrpStackLocation(Irp)->FileObject == FileObject)
        {
            RemoveEntryList(CurrentEntry);
            IoSetCancelRoutine(Irp, NULL);
            InsertTailList(&CancelList, CurrentEntry);
        }
        CurrentEntry = NextEntry;
    }
    IoReleaseCancelSpinLock(OldCancelIrql);

    while (!IsListEmpty(&CancelList))
    {
        CurrentEntry = RemoveHeadList(&CancelList);
        Irp = CONTAINING_RECORD(CurrentEntry, IRP, Tail.Overlay.ListEntry);
        Irp->IoStatus.Status = STATUS_CANCELLED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
    }
}

NTSTATUS
NTAPI
NduDispatchRead(PDEVICE_OBJECT DeviceObject,
                PIRP Irp)
{
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PNDISUIO_ADAPTER_CONTEXT AdapterContext = IrpSp->FileObject->FsContext;
    PNDISUIO_OPEN_ENTRY OpenEntry = IrpSp->FileObject->FsContext2;
    PNDISUIO_PACKET_ENTRY PacketEntry;
    PLIST_ENTRY ListEntry;
    KIRQL OldCancelIrql;

    ASSERT(DeviceObject == GlobalDeviceObject);

    /* Not opened for an adapter, or the adapter is gone */
    if (AdapterContext == NULL || OpenEntry == NULL || OpenEntry->WriteOnly)
    {
        Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);

        return STATUS_INVALID_PARAMETER;
    }

    IoAcquireCancelSpinLock(&OldCancelIrql);

    /* A queued packet completes the read at once */
    KeAcquireSpinLockAtDpcLevel(&AdapterContext->Spinlock);
    if (!IsListEmpty(&AdapterContext->PacketList))
    {
        ListEntry = RemoveHeadList(&AdapterContext->PacketList);
        PacketEntry = CONTAINING_RECORD(ListEntry, NDISUIO_PACKET_ENTRY, ListEntry);
        KeReleaseSpinLockFromDpcLevel(&AdapterContext->Spinlock);
        IoReleaseCancelSpinLock(OldCancelIrql);

        CompleteReadWithPacket(Irp, PacketEntry);
        return STATUS_SUCCESS;
    }
    KeReleaseSpinLockFromDpcLevel(&AdapterContext->Spinlock);

    if (Irp->Cancel)
    {
        IoReleaseCancelSpinLock(OldCancelIrql);

        Irp->IoStatus.Status = STATUS_CANCELLED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);

        return STATUS_CANCELLED;
    }

    /* Wait for a packet without blocking the caller. A packet that NduReceive
     * queues meanwhile is handed over once we release the cancel spin lock */
    IoMarkIrpPending(Irp);
    IoSetCancelRoutine(Irp, ReadIrpCancel);
    InsertTailList(&AdapterContext->PendingReadList, &Irp->Tail.Overlay.ListEntry);
    IoReleaseCancelSpinLock(OldCancelIrql);

    return STATUS_PENDING;
}

NTSTATUS
NTAPI
NduDispatchWrite(PDEVICE_OBJECT DeviceObject,
                 PIRP Irp)
{
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PNDISUIO_ADAPTER_CONTEXT AdapterContext = IrpSp->FileObject->FsContext;
    NDISUIO_SEND_CONTEXT SendContext;
    PNDIS_PACKET Packet;
    NDIS_STATUS Status;
    ULONG BytesCopied = 0;
    ULONG Length = IrpSp->Parameters.Write.Length;
    PUCHAR Frame = Irp->AssociatedIrp.SystemBuffer;

    ASSERT(DeviceObject == GlobalDeviceObject);

    /* Not opened for an adapter, or the adapter is gone */
    if (AdapterContext == NULL || Frame == NULL || Length == 0)
    {
        Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_PARAMETER;
    }

    /* Create a packet and buffer descriptor for this user buffer */
    Packet = CreatePacketFromPoolBuffer(AdapterContext, Frame, Length);
    if (Packet)
    {
        /* The send completes on its own event, see NduSendComplete */
        KeInitializeEvent(&SendContext.Event, NotificationEvent, FALSE);
        SendContext.Status = NDIS_STATUS_FAILURE;
        NDISUIO_SEND_CONTEXT_FROM_PACKET(Packet) = &SendContext;

        /* Send it via NDIS */
        NdisSend(&Status,
                 AdapterContext->BindingHandle,
                 Packet);

        /* Wait for the send, the packet and the buffer belong to the
         * miniport until it completes it */
        if (Status == NDIS_STATUS_PENDING)
        {
            KeWaitForSingleObject(&SendContext.Event,
                                  Executive,
                                  KernelMode,
                                  FALSE,
                                  NULL);
            Status = SendContext.Status;
        }

        /* Check if it succeeded */
        if (Status == NDIS_STATUS_SUCCESS)
            BytesCopied = Length;

        /* A late completion must not find our stack context */
        NDISUIO_SEND_CONTEXT_FROM_PACKET(Packet) = NULL;
        CleanupAndFreePacket(Packet, FALSE);
    }
    else
    {
        /* No memory */
        Status = STATUS_NO_MEMORY;
    }

    /* Complete the IRP */
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = BytesCopied;
    IoCompleteRequest(Irp, IO_NETWORK_INCREMENT);

    return Status;
}
