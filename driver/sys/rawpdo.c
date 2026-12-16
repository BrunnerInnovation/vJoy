/*--

Copyright (c) Microsoft Corporation.  All rights reserved.

    THIS CODE AND INFORMATION IS PROVIDED "AS IS" WITHOUT WARRANTY OF ANY
    KIND, EITHER EXPRESSED OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
    IMPLIED WARRANTIES OF MERCHANTABILITY AND/OR FITNESS FOR A PARTICULAR
    PURPOSE.


Module Name:

    RawPdo.c

Abstract: This module have the code enumerate a raw PDO for every device
          the filter attaches to so that it can provide a direct
          sideband communication with the usermode application.

          The toaster filter driver sample demonstrates an alternation
          approach where you can create one control-device for all the
          instances of the filter device.

Environment:

    Kernel mode only.

Hardening notes (2026):

    Every request that reaches this file comes straight from user mode through
    a device that any user may open, so nothing in a request is trusted:

    - The device id of a handle is validated when the handle is created
      (vJoy_EvtDeviceFileCreate) and again before every use as an array index
      (RAW_ID_IS_DEVICE). A handle with id 0 is the "general purpose" handle
      (\Device_000); it never indexes a per-device array.
    - Buffer lengths are checked before any buffer is touched and every output
      buffer is zero-filled before it is written, so no stale pool or stack
      bytes are returned to user mode.
    - Per-device state that is shared with the HID side of the driver is read
      and written under DEVICE_EXTENSION::positionLock (a spin lock).

    IRQL: the default queue of the raw PDO is created with
    WdfExecutionLevelPassive, so vJoy_EvtIoDeviceControlForRawPdo always runs
    at PASSIVE_LEVEL. The file create/cleanup callbacks are called by the
    framework at PASSIVE_LEVEL.

--*/

#include <vjoy.h>
#include "rawpdo.h"
#include <Ntddk.h>

#if defined(EVENT_TRACING)
#include "rawpdo.tmh"
#endif

#ifdef ALLOC_PRAGMA
#pragma alloc_text( PAGE, rawEvtCleanupCallback)
// vJoy_EvtDeviceFileCreate and vJoy_EvtFileCleanup take a spin lock, so they
// must stay in non-pageable code: a page fault at DISPATCH_LEVEL is fatal.
#endif

// Value returned by GetIdFromRawPdoRequest() when the request has no usable file object
#define RAW_ID_INVALID          ((USHORT)0xFFFF)

// TRUE if id addresses one of the per-device arrays (index = id-1)
#define RAW_ID_IS_DEVICE(_id_)  (((_id_) >= 1) && ((_id_) <= VJOY_MAX_N_DEVICES))

// Bit of device id (1-based) in RPDO_DEVICE_DATA::UsedInterfacesMask
#define RAW_ID_MASK(_id_)       ((USHORT)(1U << ((_id_) - 1)))

// Number of characters in VJOY_INTERFACE ("Device_"), without the terminating NUL
#define RAW_INTERFACE_PREFIX_CCH    (RTL_NUMBER_OF(VJOY_INTERFACE) - 1)

// Maximum number of characters of the numeric part of the interface name ("000")
#define RAW_INTERFACE_ID_MAX_CCH    4


/*
    Retrieves the output buffer of a request, verifies that it holds at least
    MinLength bytes (and at least one byte) and zero-fills all of it.

    The caller must have read everything it needs from the input buffer before
    calling this function: for METHOD_BUFFERED requests the input and the output
    buffers are the same memory.

    IRQL: <= DISPATCH_LEVEL
*/
static
NTSTATUS
RawRetrieveZeroedOutputBuffer(
    _In_  WDFREQUEST    Request,
    _In_  size_t        MinLength,
    _Out_ PVOID*        Buffer,
    _Out_ size_t*       Length
)
{
    NTSTATUS    status;
    PVOID       buffer = NULL;
    size_t      length = 0;

    *Buffer = NULL;
    *Length = 0;

    if (MinLength < 1)
        MinLength = 1;

    status = WdfRequestRetrieveOutputBuffer(Request, MinLength, &buffer, &length);
    if (!NT_SUCCESS(status))
        return status;

    if (!buffer || length < MinLength)
        return STATUS_BUFFER_TOO_SMALL;

    RtlZeroMemory(buffer, length);

    *Buffer = buffer;
    *Length = length;
    return STATUS_SUCCESS;
}


VOID
vJoy_EvtIoDeviceControlForRawPdo(
    IN WDFQUEUE      Queue,
    IN WDFREQUEST    Request,
    IN size_t        OutputBufferLength,
    IN size_t        InputBufferLength,
    IN ULONG         IoControlCode
)
/*++

Routine Description:

    This routine is the dispatch routine for device control requests.

    IRQL: PASSIVE_LEVEL (the queue is created with WdfExecutionLevelPassive).

Arguments:

    Queue - Handle to the framework queue object that is associated
            with the I/O request.
    Request - Handle to a framework request object.

    OutputBufferLength - length of the request's output buffer,
                        if an output buffer is available.
    InputBufferLength - length of the request's input buffer,
                        if an input buffer is available.

    IoControlCode - the driver-defined or system-defined I/O control code
                    (IOCTL) that is associated with the request.

Return Value:

   VOID

--*/
{
    NTSTATUS            status = STATUS_SUCCESS;
    PDEVICE_EXTENSION   pDevContext = NULL;
    PVOID               buffer = NULL;
    size_t              bufSize = 0;
    WDFDEVICE           hRawDevice = WdfIoQueueGetDevice(Queue);
    PRPDO_DEVICE_DATA   pdoData = PdoGetData(hRawDevice);

    JOYSTICK_POSITION*  iReport;
    WDFFILEOBJECT       FileObj;
    USHORT              id = 0;
    PFILEOBJECT_EXTENSION pExtension = NULL;

    PUCHAR              GenBuffer = NULL;
    size_t              bytesReturned = 0;
    ULONG               bytesToCopy = 0;
    BYTE                Byte_tmp;
    DWORD               CallingProcessId;
    INT                 SizeNeeded;

    UNREFERENCED_PARAMETER(InputBufferLength);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo: entering with ioctl=0x%x\n", IoControlCode);

    //
    // Nothing can be done without the context of the raw PDO and of its parent
    //
    if (!pdoData || !pdoData->hParentDevice) {
        WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
        return;
    }
    pDevContext = GetDeviceContext(pdoData->hParentDevice);
    if (!pDevContext) {
        WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
        return;
    }

    //
    // Process the ioctl and complete it when you are done.
    // Since the queue is configured for serial dispatch, you will
    // not receive another ioctl request until you complete this one.
    //

    switch (IoControlCode) {
        case 1234: // TODO: Remove for production
            break; // Testing

        case GET_DEV_STAT:
            // Get information for a device by device ID
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DEV_STAT]:\n");

            // Output: 1 byte of flags + 4 bytes of process id
            if (OutputBufferLength < 5) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DEV_STAT]: failed - output length=%d\n", (ULONG)OutputBufferLength);
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Get the id number from input buffer (exactly one byte).
            // This must be done before the output buffer is zeroed: both buffers
            // are the same memory for a METHOD_BUFFERED request.
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(BYTE), &buffer, &bufSize);
            if (!NT_SUCCESS(status) || !buffer || (bufSize != sizeof(BYTE))) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DEV_STAT]: failed to retrieve input buffer\n");
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Get target ID - it comes from the caller, so it must be range-checked
            id = *(BYTE*)buffer;
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DEV_STAT]: id=%d\n", id);
            if (!RAW_ID_IS_DEVICE(id)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DEV_STAT]: id=%d out of range\n", id);
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Get the (zeroed) output buffer
            status = RawRetrieveZeroedOutputBuffer(Request, 5, (PVOID*)&GenBuffer, &bytesReturned);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DEV_STAT]: failed to retrieve output buffer\n");
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Put data into output buffer
            // Byte 1:
            // Bit 0: Implemented?
            // Bit 1: FFB Device Enabled?
            // Bit 2: File Object associated with this device?
            // Byte2-5: Process ID
            //
            // The file object of the owner may be going through cleanup on another
            // thread: its context is only touched under the lock, which the cleanup
            // routine takes before it removes the file object from the table.
            Byte_tmp = 0;
            CallingProcessId = 0;

            WdfSpinLockAcquire(pDevContext->positionLock);
            if (pDevContext->DeviceImplemented[id - 1])
                Byte_tmp |= 1;
            if (pDevContext->FfbEnable[id - 1])
                Byte_tmp |= 2;
            FileObj = pDevContext->DeviceFileObject[id - 1];
            if (FileObj) {
                Byte_tmp |= 4;
                pExtension = GetFileObjectContext(FileObj);
                if (pExtension)
                    CallingProcessId = pExtension->CallingProcessId;
            }
            WdfSpinLockRelease(pDevContext->positionLock);

            GenBuffer[0] = Byte_tmp;
            RtlCopyMemory(&GenBuffer[1], &CallingProcessId, sizeof(DWORD));
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DEV_STAT]: buffer[0]=0x%02X (options bits) ProcessID=%d\n", Byte_tmp, CallingProcessId);

            // Complete the transaction
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesReturned);
            return;



        case GET_DRV_INFO:
            // Get information for this driver
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DRV_INFO]\n");

            // Output buffer must be at least one byte
            status = RawRetrieveZeroedOutputBuffer(Request, 1, (PVOID*)&GenBuffer, &bytesReturned);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DRV_INFO]: failed to retrieve output buffer\n");
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Return the data in the output buffer
            // BYTE 0 //////////////////////////////
            // Bit 0	: Supports FFB?
            // Bit 1	: Reserved
            // Bit 2	: Mode: Multi-device
            // Bit 3	: Mode: FFB
            // BYTE 1 //////////////////////////////
            // Bits 0-7	: Maximum number of possible devices (16 ==> 255)  not regarding to mode
            // BYTE 2 //////////////////////////////
            // Bits 0-7	: Number of existing devices
            // BYTE 3 //////////////////////////////
            // Bits 0-7	: Number of devices that can still be implemented (This is the number of possible devices for the current mode minus the number of already existing devices).

            //////////////////////////////////
            // Byte 0
            Byte_tmp = 0;
#ifdef VJOY_HAS_FFB
            Byte_tmp |= 0x01; // FFB Supported by driver
#endif
            Byte_tmp |= 0x00; // Default Mode (TODO: Change to real mode when Implemented) Multi-Device=0x04; FFB=0x80
            GenBuffer[0] = Byte_tmp;

            // Number of existing devices (one consistent snapshot for bytes 2 and 3)
            Byte_tmp = (BYTE)(pDevContext->nDevices);

            // Byte 1
            if (bytesReturned >= 2)
                GenBuffer[1] = VJOY_MAX_N_DEVICES;

            // Byte 2
            if (bytesReturned >= 3)
                GenBuffer[2] = Byte_tmp;

            // Byte 3 - TODO: Change according to mode
            if (bytesReturned >= 4)
                GenBuffer[3] = (BYTE)(VJOY_MAX_N_DEVICES - Byte_tmp);
            //////////////////////////////////

            // Complete the transaction
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesReturned);
            return;


        case GET_DEV_INFO:
            // Get information for this device (and for the driver)
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo: case GET_DEV_INFO\n");

            status = RawRetrieveZeroedOutputBuffer(Request, 6, (PVOID*)&GenBuffer, &bytesReturned);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DEV_INFO]: output buffer missing or too small (should be >=6)\n");
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Get the context, id and the status
            id = GetIdFromRawPdoRequest(Request, pExtension);

            // Illegal ID
            if (id == RAW_ID_INVALID) {
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Copy the state to the buffer
            GenBuffer[0] = (BYTE)id;
            GenBuffer[1] = (BYTE)(pDevContext->nDevices);
            GenBuffer[2] = 1; // Historical: always reported as implemented (a handle with id>0 can only be opened on an implemented device)
            GenBuffer[3] = VJOY_MAX_N_DEVICES;
#ifdef VJOY_HAS_FFB
            GenBuffer[4] = 1; // Driver does support FFB
#else
            GenBuffer[4] = 0; // Driver does not support FFB
#endif
            // Device support FFB. The general purpose handle (id 0) has no device behind it.
            GenBuffer[5] = RAW_ID_IS_DEVICE(id) ? (BYTE)(pDevContext->FfbEnable[id - 1]) : 0;

            // Complete the transaction
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesReturned);
            return;

        case 0x910: // Backward compatibility value of 	LOAD_POSITIONS
        case LOAD_POSITIONS:
            //
            // HOT PATH: one call per feeder update.
            // No allocation; one spin lock acquisition inside LoadPositions()
            // and, if hidclass has a read pending, one request completion.
            //
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[LOAD_POSITIONS]:\n");

            // The whole structure must be present in the input buffer
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(JOYSTICK_POSITION), &buffer, &bufSize);
            if (!NT_SUCCESS(status))
                break;
            if (!buffer || bufSize < sizeof(JOYSTICK_POSITION)) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            // Get interface that this IRP came from,
            // then get the implicated id of the top-level collection
            id = GetIdFromRawPdoRequest(Request, pExtension);

            // Illegal ID
            if (id == RAW_ID_INVALID) {
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Get the incoming report and compare the id in the report
            // to the implicated id of the top-level collection
            // They should match
            iReport = (JOYSTICK_POSITION*)buffer;
            if (iReport->bDevice != id) {
                WdfRequestComplete(Request, STATUS_CANCELLED);
                return;
            };

            // LoadPositions() rejects id 0 (general purpose handle), ids out of
            // range and devices that are not (or no longer) implemented.
            status = LoadPositions(iReport, pDevContext, bufSize);
            if (!NT_SUCCESS(status))
                break;

            // Hand the fresh data to hidclass right away if it has a read pending.
            // If it has none, the data stays marked as ready and is delivered as
            // soon as the next IOCTL_HID_READ_REPORT arrives (see hid.c), so the
            // outcome of this call is not an error for the feeder.
            (VOID)vJoyCompleteReadReport(pdoData->hParentDevice, (UCHAR)id);
            status = STATUS_SUCCESS;
            break;

        case GET_POSITIONS:
            /* Get position struct for the device */
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_POSITIONS]:\n");

            // Get the context, id and the status
            id = GetIdFromRawPdoRequest(Request, pExtension);

            // Check for Illegal ID (the general purpose handle has no positions)
            if (!RAW_ID_IS_DEVICE(id)) {
                TraceEvents(TRACE_LEVEL_WARNING, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_POSITIONS]: Bad id=%d\n", id);

                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Calculate the size of buffer needed
            bytesToCopy = sizeof(JOYSTICK_POSITION);
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_POSITIONS]: bytesToCopy=%d\n", bytesToCopy);

            //// Interprete the size of the output buffer
            // If it can hold a JOYSTICK_POSITION then the positions are returned
            // If it can hold an INT then this is a request for the size of the buffer needed
            // Otherwise this is an error
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(INT), (PVOID*)&GenBuffer, &bytesReturned);
            if (!NT_SUCCESS(status) || !GenBuffer || bytesReturned < sizeof(INT)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_POSITIONS]: failed\n");
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }

            if (bytesReturned >= bytesToCopy) {
                // Copy data to output buffer.
                // Zero it first: JOYSTICK_POSITION has padding bytes that must not
                // carry stale kernel data to user mode.
                RtlZeroMemory(GenBuffer, bytesToCopy);
                status = GetPositions((PJOYSTICK_POSITION)GenBuffer, pDevContext, (UCHAR)id, bytesToCopy);
                if (!NT_SUCCESS(status)) {
                    WdfRequestComplete(Request, status);
                    return;
                }
                WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesToCopy);
                return;
            }

            // Request for the size of the buffer
            SizeNeeded = (INT)bytesToCopy;
            RtlCopyMemory(GenBuffer, &SizeNeeded, sizeof(INT));
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(INT));
            return;

        case GET_FFB_STAT:
            /* Get the status of the FFB mechanism */
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_FFB_STAT]:\n");

            status = RawRetrieveZeroedOutputBuffer(Request, 1, (PVOID*)&GenBuffer, &bytesReturned);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_FFB_STAT]: failed to retrieve output buffer\n");
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Get the context, id and the status
            id = GetIdFromRawPdoRequest(Request, pExtension);

            // Illegal ID
            if (id == RAW_ID_INVALID) {
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Copy the state to the buffer (the general purpose handle has no FFB)
            GenBuffer[0] = RAW_ID_IS_DEVICE(id) ? (BYTE)(pDevContext->FfbEnable[id - 1]) : 0;

            // Complete the transaction
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesReturned);
            return;

        case SET_FFB_STAT:
            /*Set the status of the FFB mechanism - Obsolete*/
            // METHOD_NEITHER: the user buffers of this request are never touched.
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[SET_FFB_STAT]:\n");

            // Get interface that this IRP came from,
            // then get the implicated id of the top-level collection
            id = GetIdFromRawPdoRequest(Request, pExtension);
            // Illegal ID
            if (id == RAW_ID_INVALID) {
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Obsolete: nothing to do
            WdfRequestComplete(Request, STATUS_SUCCESS);
            return;

        case GET_FFB_DATA:
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_FFB_DATA]:\n");

            // Get interface that this IRP came from,
            // then get the implicated id of the top-level collection
            id = GetIdFromRawPdoRequest(Request, pExtension);

            // If this is not a device handle or FFB is not active then just reject this request
            if (!RAW_ID_IS_DEVICE(id) || !pDevContext->FfbEnable[id - 1]) {
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // If FFB is active then forward this request to the ReadQ and return.
            // The request is no longer owned by this function once it was forwarded.
            status = WdfRequestForwardToIoQueue(Request, pDevContext->FfbReadQ[id - 1]);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL,
                    "vJoy_EvtIoDeviceControlForRawPdo[GET_FFB_DATA]: WdfRequestForwardToIoQueue (FfbReadQ[%d]) failed with status: 0x%x\n", id - 1, status);
                WdfRequestComplete(Request, status);
            }
            return;


        case GET_FFB_PID_DATA:
            /* Get the status of the FFB data like Block Index */
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_FFB_PID_DATA]: begin\n");

            if (OutputBufferLength < sizeof(FFB_DEVICE_PID)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }

            status = RawRetrieveZeroedOutputBuffer(Request, sizeof(FFB_DEVICE_PID), (PVOID*)&GenBuffer, &bytesReturned);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_FFB_PID_DATA]: failed to retrieve output buffer, stt=%x\n", status);
                WdfRequestComplete(Request, (status == STATUS_BUFFER_TOO_SMALL) ? STATUS_BUFFER_TOO_SMALL : STATUS_NO_SUCH_DEVICE);
                return;
            }

            // Get the context, id and the status
            id = GetIdFromRawPdoRequest(Request, pExtension);
            // Illegal ID (the general purpose handle has no PID data)
            if (!RAW_ID_IS_DEVICE(id)) {
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            }

            // Copy the state to the buffer
            WdfSpinLockAcquire(pDevContext->positionLock);
            RtlCopyMemory(GenBuffer, &pDevContext->FfbPIDData[id - 1], sizeof(FFB_DEVICE_PID));
            WdfSpinLockRelease(pDevContext->positionLock);
            TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_FFB_PID_DATA]: done copying PID\n");

            // Complete the transaction
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesReturned);
            return;

        case SET_FFB_PID_DATA:
            /* Set the status of the FFB data like Block Index */
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[SET_FFB_PID_DATA]: begin\n");

            // Get input buffer
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(FFB_DEVICE_PID), &buffer, &bufSize);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[SET_FFB_PID_DATA]: failed to retrieve input buffer, stt=%x\n", status);
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            }

            // Check size
            if (!buffer || bufSize < sizeof(FFB_DEVICE_PID)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }

            // Get interface that this IRP came from,
            // then get the implicated id of the top-level collection
            id = GetIdFromRawPdoRequest(Request, pExtension);
            // Illegal ID (the general purpose handle has no PID data)
            if (!RAW_ID_IS_DEVICE(id)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[SET_FFB_PID_DATA]: failed with id=%d\n", id);
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            }

            TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[SET_FFB_PID_DATA]: id=%d\n", id);

            // Copy PID data.
            // The content is caller-controlled: every consumer of FfbPIDData
            // range-checks the indexes it takes from it (see Ffb_* in hid.c).
            WdfSpinLockAcquire(pDevContext->positionLock);
            RtlCopyMemory(&pDevContext->FfbPIDData[id - 1], buffer, sizeof(FFB_DEVICE_PID));
            WdfSpinLockRelease(pDevContext->positionLock);
            TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[SET_FFB_PID_DATA]: done copying PID\n");

            // WdfRequestComplete(Request, status) will be done after the switch()
            // so we just break.
            status = STATUS_SUCCESS;
            break;

        case GET_DRV_DEV_EN:
            // Get the number of devices that are currently enabled
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo: Case GET_DRV_DEV_EN\n");

            status = RawRetrieveZeroedOutputBuffer(Request, 1, (PVOID*)&GenBuffer, &bytesReturned);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DRV_DEV_EN]: failed to retrieve output buffer\n");
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // The number of the currently enabled devices
            GenBuffer[0] = (BYTE)(pDevContext->nDevices);

            // Complete the transaction
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesReturned);
            return;

        case GET_DRV_DEV_MAX:
            // Get the max possible number of devices that this driver supports
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo: Case GET_DRV_DEV_MAX\n");

            status = RawRetrieveZeroedOutputBuffer(Request, 1, (PVOID*)&GenBuffer, &bytesReturned);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[GET_DRV_DEV_MAX]: failed to retrieve output buffer\n");
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // The number of the max supported devices
            GenBuffer[0] = VJOY_MAX_N_DEVICES;

            // Complete the transaction
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesReturned);
            return;


        case IS_DRV_FFB_CAP:
            // Test is this version of vJoy driver supports FFB
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo: Case IS_DRV_FFB_CAP\n");

            status = RawRetrieveZeroedOutputBuffer(Request, 1, (PVOID*)&GenBuffer, &bytesReturned);
            if (!NT_SUCCESS(status)) {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[IS_DRV_FFB_CAP]: failed to retrieve output buffer\n");
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Yes, this driver supports FFB
            GenBuffer[0] = 1;

            // Complete the transaction
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesReturned);
            return;

        case RESET_DEV:
            /* Resets device(s) to predefined values */
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo: Case RESET_DEV\n");

            // then get the implicated id of the top-level collection
            id = GetIdFromRawPdoRequest(Request, pExtension);
            TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo[RESET_DEV]: ID=%d\n", id);

            // Sanity check
            if (id == RAW_ID_INVALID) {
                WdfRequestComplete(Request, STATUS_NO_SUCH_DEVICE);
                return;
            };

            // Reset device(s): id>0 resets one device, id==0 resets all of them.
            // Reads the registry: PASSIVE_LEVEL only (guaranteed by the queue).
            status = ResetDevice(id, pDevContext);
            WdfRequestCompleteWithInformation(Request, status, 0);
            return;

        default:
            // Historical behaviour, kept for compatibility: codes that are not
            // handled here complete successfully with no data.
            break;
    }

    // Default catch-up code for cases that did not return immediatly
    WdfRequestComplete(Request, status);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoy_EvtIoDeviceControlForRawPdo: exiting with stt=0x%x\n", status);

    return;
}

#define MAX_ID_LEN 128

NTSTATUS
vJoy_CreateRawPdo(
    WDFDEVICE       Device,
    ULONG           InstanceNo
)
/*++

Routine Description:

    This routine creates and initialize a PDO.

    IRQL: PASSIVE_LEVEL (called from EvtDeviceAdd).

Arguments:

Return Value:

    NT Status code.

--*/
{
    NTSTATUS                    status;
    PWDFDEVICE_INIT             pDeviceInit = NULL;
    PRPDO_DEVICE_DATA           pdoData = NULL;
    WDFDEVICE                   RawPdoDevice = NULL;
    WDF_OBJECT_ATTRIBUTES       pdoAttributes;
    WDF_OBJECT_ATTRIBUTES       queueAttributes;
    WDF_DEVICE_PNP_CAPABILITIES pnpCaps;
    WDF_IO_QUEUE_CONFIG         ioQueueConfig;
    WDFQUEUE                    queue;
    WDF_DEVICE_STATE            deviceState;
    PDEVICE_EXTENSION			devExt;
    DECLARE_CONST_UNICODE_STRING(deviceId, VJOY_RAW_DEVICE_ID);
    //DECLARE_CONST_UNICODE_STRING(hardwareId,VJOY_HARDWARE_ID );
    DECLARE_CONST_UNICODE_STRING(deviceLocation, L"vJoy Raw Device\0");
    DECLARE_UNICODE_STRING_SIZE(buffer, MAX_ID_LEN);
    PDEVICE_OBJECT				RawPdoDeviceObject;
    PDEVICE_OBJECT				ParentDeviceObject;
    //DECLARE_CONST_UNICODE_STRING(
    //	SDDL_DEVOBJ_SYS_ALL_ADM_RWX_WORLD_R_RES_R,
    //	L"D:P(A;;GA;;;SY)(A;;GRGWGX;;;BA)(A;;GR;;;WD)(A;;GR;;;RC)"
    //	);
    DECLARE_CONST_UNICODE_STRING(
    SDDL_DEVOBJ_SYS_ALL_ADM_RWX_WORLD_RWX_RES_R,
        L"D:P(A;;GA;;;SY)(A;;GRGWGX;;;BA)(A;;GRGWGX;;;WD)(A;;GR;;;RC)"
        );

    int iInterface;
    WCHAR RefStr[20];
    UNICODE_STRING RefStr2;
    WDF_FILEOBJECT_CONFIG FileObjInit;
    WDF_OBJECT_ATTRIBUTES       FileObjAttributes;


    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_CreateRawPdo: entering\n");


    //
    // Allocate a WDFDEVICE_INIT structure and set the properties
    // so that we can create a device object for the child.
    //
    pDeviceInit = WdfPdoInitAllocate(Device);

    if (pDeviceInit == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfPdoInitAllocate", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }


    //
    // Mark the device RAW so that the child device can be started
    // and accessed without requiring a function driver. Since we are
    // creating a RAW PDO, we must provide a class guid.
    //
    status = WdfPdoInitAssignRawDevice(pDeviceInit, &GUID_DEVINTERFACE_VJOY);
    if (!NT_SUCCESS(status)) {
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfPdoInitAssignRawDevice", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }

    // TODO: Assign correct SDDL
    ////
    status = WdfDeviceInitAssignSDDLString(pDeviceInit,
        &SDDL_DEVOBJ_SYS_ALL_ADM_RWX_WORLD_RWX_RES_R);
    if (!NT_SUCCESS(status)) {
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfDeviceInitAssignSDDLString", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }


    //
    // Assign DeviceID - This will be reported to IRP_MN_QUERY_ID/BusQueryDeviceID
    //
    status = WdfPdoInitAssignDeviceID(pDeviceInit, &deviceId);
    if (!NT_SUCCESS(status)) {
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfPdoInitAssignDeviceID", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }


    //
    // We could be enumerating more than one children if the filter attaches
    // to multiple instances of keyboard, so we must provide a
    // BusQueryInstanceID. If we don't, system will throw CA bugcheck.
    //
    status = RtlUnicodeStringPrintf(&buffer, VJOY_DEVICE_INSTANCE, InstanceNo);
    if (!NT_SUCCESS(status)) {
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"RtlUnicodeStringPrintf (1)", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }

    status = WdfPdoInitAssignInstanceID(pDeviceInit, &buffer);
    if (!NT_SUCCESS(status)) {
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfPdoInitAssignInstanceID", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }

    //
    // Provide a description about the device. This text is usually read from
    // the device. This text is displayed momentarily by the PnP manager while
    // it's looking for a matching INF. If it finds one, it uses the Device
    // Description from the INF file to display in the device manager.
    // Since our device is raw device and we don't provide any hardware ID
    // to match with an INF, this text will be displayed in the device manager.
    //
    status = RtlUnicodeStringPrintf(&buffer, VJOY_DEVICE_TEXT_409); // English - United States
    if (!NT_SUCCESS(status)) {
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"RtlUnicodeStringPrintf (2)", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }

    //
    // You can call WdfPdoInitAddDeviceText multiple times, adding device
    // text for multiple locales. When the system displays the text, it
    // chooses the text that matches the current locale, if available.
    // Otherwise it will use the string for the default locale.
    // The driver can specify the driver's default locale by calling
    // WdfPdoInitSetDefaultLocale.
    //
    status = WdfPdoInitAddDeviceText(pDeviceInit,
        &buffer,
        &deviceLocation,
        0x409 // English - United States
    );
    if (!NT_SUCCESS(status)) {
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfPdoInitAddDeviceText (1)", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }

    WdfPdoInitSetDefaultLocale(pDeviceInit, 0x409); // English - United States

    WdfDeviceInitSetExclusive(pDeviceInit, FALSE);

    // Create a WDFFILEOBJECT
    WDF_OBJECT_ATTRIBUTES_INIT(&FileObjAttributes);
    WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&FileObjAttributes, FILEOBJECT_EXTENSION);
    WDF_FILEOBJECT_CONFIG_INIT(&FileObjInit, vJoy_EvtDeviceFileCreate, WDF_NO_EVENT_CALLBACK, vJoy_EvtFileCleanup);
    WdfDeviceInitSetFileObjectConfig(pDeviceInit, &FileObjInit, &FileObjAttributes);


    //
    // Initialize the attributes to specify the size of PDO device extension.
    // All the state information private to the PDO will be tracked here.
    //
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&pdoAttributes, RPDO_DEVICE_DATA);
    pdoAttributes.EvtCleanupCallback = rawEvtCleanupCallback;

    //
    // Set up our queue to allow forwarding of requests to the parent
    // This is done so that the cached data can be retrieved
    //
    //WdfPdoInitAllowForwardingRequestToParent(pDeviceInit);
    // TODO: Replace the above because it is needed for WdfRequestForwardToParentDeviceIoQueue()

    status = WdfDeviceCreate(&pDeviceInit, &pdoAttributes, &RawPdoDevice);
    if (!NT_SUCCESS(status)) {
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfDeviceCreate", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }

    //
    // Get the device context.
    //
    pdoData = PdoGetData(RawPdoDevice);
    pdoData->InstanceNo = InstanceNo;
    pdoData->hParentDevice = Device;

    // Mark all interfaces as unused
    pdoData->UsedInterfacesMask = 0;

    //
    // Save the I/O target handle and adjust the I/O stack size:
    //
    devExt = GetDeviceContext(Device);
    pdoData->IoTargetToParent = devExt->IoTargetToSelf;
    RawPdoDeviceObject = WdfDeviceWdmGetDeviceObject(RawPdoDevice);
    ParentDeviceObject = WdfDeviceWdmGetDeviceObject(Device);
    RawPdoDeviceObject->StackSize = ParentDeviceObject->StackSize+1;

    //
    // Configure the default queue associated with the control device object
    // to be Serial so that request passed to EvtIoDeviceControl are serialized.
    // A default queue gets all the requests that are not
    // configure-fowarded using WdfDeviceConfigureRequestDispatching.
    //
    // The queue callbacks read the registry (RESET_DEV), so the queue is
    // constrained to PASSIVE_LEVEL: should a request ever be presented at
    // DISPATCH_LEVEL the framework defers the callback to a work item.
    //

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&ioQueueConfig,
        WdfIoQueueDispatchSequential);

    ioQueueConfig.EvtIoDeviceControl = vJoy_EvtIoDeviceControlForRawPdo;

    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttributes);
    queueAttributes.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfIoQueueCreate(RawPdoDevice,
        &ioQueueConfig,
        &queueAttributes,
        &queue // pointer to default queue
    );
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "WdfIoQueueCreate failed 0x%x\n", status);
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfIoQueueCreate", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }

    //
    // Set some properties for the child device.
    //
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);

    pnpCaps.Removable = WdfTrue; // Remove Icon from " Devices and Printers"
    pnpCaps.SurpriseRemovalOK = WdfTrue;
    pnpCaps.NoDisplayInUI = WdfTrue;

    // pnpCaps.Address  = InstanceNo;
    pnpCaps.UINumber = 0;

    WdfDeviceSetPnpCapabilities(RawPdoDevice, &pnpCaps);

    //
    // TODO: In addition to setting NoDisplayInUI in DeviceCaps, we
    // have to do the following to hide the device. Following call
    // tells the framework to report the device state in
    // IRP_MN_QUERY_DEVICE_STATE request.
    //
    WDF_DEVICE_STATE_INIT(&deviceState);
    deviceState.DontDisplayInUI = WdfTrue; // Remove Icon from Device manager
    WdfDeviceSetDeviceState(RawPdoDevice, &deviceState);

    //
    // Create 16 interfaces
    //
    for (iInterface = 1; iInterface <= VJOY_MAX_N_DEVICES; iInterface++) {
        status = RtlStringCchPrintfW((NTSTRSAFE_PWSTR)RefStr, RTL_NUMBER_OF(RefStr), VJOY_INTERFACE L"%03d", iInterface);
        if (!NT_SUCCESS(status)) {
            LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"RtlStringCchPrintfW", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
            goto Cleanup;
        }
        RtlInitUnicodeString(&RefStr2, (PCWSTR)RefStr);
        status = WdfDeviceCreateDeviceInterface(RawPdoDevice, &GUID_DEVINTERFACE_VJOY, &RefStr2);

        if (!NT_SUCCESS(status)) {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "WdfDeviceCreateDeviceInterface number %d failed 0x%x\n", iInterface, status);
            LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfDeviceCreateDeviceInterface", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
            goto Cleanup;
        }
    };


    //
    // Add this device to the FDO's collection of children.
    // After the child device is added to the static collection successfully,
    // driver must call WdfPdoMarkMissing to get the device deleted. It
    // shouldn't delete the child device directly by calling WdfObjectDelete.
    //
    status = WdfFdoAddStaticChild(Device, RawPdoDevice);
    if (!NT_SUCCESS(status)) {
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfFdoAddStaticChild", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        goto Cleanup;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_CreateRawPdo: exiting\n");

    return STATUS_SUCCESS;

Cleanup:

    TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "vJoy_CreateRawPdo failed %x\n", status);
    //
    // Call WdfDeviceInitFree if you encounter an error while initializing
    // a new framework device object. If you call WdfDeviceInitFree,
    // do not call WdfDeviceCreate.
    //
    if (pDeviceInit != NULL) {
        WdfDeviceInitFree(pDeviceInit);
    }

    if (RawPdoDevice) {
        WdfObjectDelete(RawPdoDevice);
    }

    return status;
}


VOID
rawEvtCleanupCallback(
    IN WDFDEVICE Device
)
{
    UNREFERENCED_PARAMETER(Device);
    PAGED_CODE();
    //NTSTATUS status;

    //status = WdfPdoMarkMissing(Device);
}


/*
 handles operations that must be performed when an application requests access to a device.

 The name of the file is the reference string of the device interface that the
 application opened: "\Device_nnn" where nnn is the device id (000 = general
 purpose handle that is not tied to a device, 001-016 = a vJoy device).

 The name comes from the caller of CreateFile and may be anything - including
 nothing at all when the raw PDO is opened by its device name rather than
 through one of its interfaces. In that case the UNICODE_STRING has a NULL
 buffer and a zero length (this used to crash the system: bugcheck 0x3B in the
 string copy that read the id at Buffer+8).

 IRQL: PASSIVE_LEVEL on entry. Not pageable: raises to DISPATCH_LEVEL while it
 holds positionLock.
 */
VOID vJoy_EvtDeviceFileCreate(
    __in  WDFDEVICE Device,
    __in  WDFREQUEST Request,
    __in  WDFFILEOBJECT FileObject
)
{
    PCUNICODE_STRING pName;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG  id = 0;
    PFILEOBJECT_EXTENSION pExtension = NULL;
    PDEVICE_EXTENSION    pDevContext = NULL;
    PRPDO_DEVICE_DATA	pPdoData = NULL;
    size_t nameCch;
    size_t idStart;
    size_t idEnd;
    size_t i;
    WCHAR c;
    DWORD_PTR ProcessId;
    BOOLEAN noDevice = FALSE;
    BOOLEAN inUse = FALSE;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtDeviceFileCreate: entering\n");

    ProcessId = (DWORD_PTR)PsGetCurrentProcessId();

    // Get the context space of the file object. It is zero-initialized by the
    // framework: id==0 and no parent until this function says otherwise.
    if (!FileObject)
        goto going_out;
    pExtension = GetFileObjectContext(FileObject);
    if (!pExtension)
        goto going_out;

    // Get the filename of the file object
    pName = WdfFileObjectGetFileName(FileObject);
    if (!pName || !pName->Buffer)
        goto going_out;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtDeviceFileCreate: File name=%wZ\n", pName);

    // Extract id from interface number.
    // The name must hold at least the backslash and the interface prefix; the
    // numeric part (up to RAW_INTERFACE_ID_MAX_CCH characters) follows it.
    // UNICODE_STRING is counted, not NUL-terminated: never read past Length.
    nameCch = pName->Length / sizeof(WCHAR);
    idStart = RAW_INTERFACE_PREFIX_CCH + 1;
    if (nameCch < idStart)
        goto going_out;

    idEnd = idStart + RAW_INTERFACE_ID_MAX_CCH;
    if (idEnd > nameCch)
        idEnd = nameCch;

    // Convert "000" to integer (0). Conversion stops at the first character
    // that is not a decimal digit; no digits at all means id 0.
    for (i = idStart; i < idEnd; i++) {
        c = pName->Buffer[i];
        if (c < L'0' || c > L'9')
            break;
        id = id * 10 + (ULONG)(c - L'0');
    }

    // The id indexes arrays of VJOY_MAX_N_DEVICES entries
    if (id > VJOY_MAX_N_DEVICES)
        goto going_out;

    if (id>0) {
        // Verify that this interface has a corresponding device
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtDeviceFileCreate: ID=%d\n", id);
        pPdoData = PdoGetData(Device);
        if (!pPdoData || !pPdoData->hParentDevice)
            goto going_out;
        pDevContext = GetDeviceContext(pPdoData->hParentDevice);
        if (!pDevContext)
            goto going_out;

        // Test that the device exists and that this interface is not in use,
        // then claim it. Test and claim are one atomic step: two processes
        // that open the same device at the same time cannot both win.
        WdfSpinLockAcquire(pDevContext->positionLock);
        if (!pDevContext->positions[id - 1]) {
            noDevice = TRUE;
        } else if (pPdoData->UsedInterfacesMask & RAW_ID_MASK(id)) {
            inUse = TRUE;
        } else {
            ///// This is a successful file creation - Now record the file details

            // vJoy Device ID
            pPdoData->UsedInterfacesMask |= RAW_ID_MASK(id);

            // Put id and the parent (Raw PDO) context in file object context space
            pExtension->pParentRawDeviceContext = pPdoData;
            pExtension->id = (int)id;

            // Get the id of the calling process
            pExtension->CallingProcessId = (DWORD)(ProcessId & 0xFFFFFFFF);

            // Put the file object in the FDO extension
            pDevContext->DeviceFileObject[id - 1] = FileObject;
        }
        WdfSpinLockRelease(pDevContext->positionLock);

        if (noDevice)
            goto going_out;

        if (inUse) {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtDeviceFileCreate: PID=%d Failed (Access Denied)\n", (ULONG)ProcessId);
            WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
            return;
        }

        TraceEvents(TRACE_LEVEL_WARNING, DBG_INIT, "vJoy_EvtDeviceFileCreate: PID=%d\n", (ULONG)ProcessId);

        // Activate FFB Queues
        FfbActiveSet(TRUE, (int)id, pDevContext);

        WdfRequestComplete(Request, status);
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtDeviceFileCreate: exiting with stt=0x%x\n", status);
        return;

    } // if (id>0)

    // Case of General purpose and non device-specific Interface
    else // if (id<1)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtDeviceFileCreate(2nd case): ID=%d\n", id);
        WdfRequestComplete(Request, status);
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtDeviceFileCreate: exiting with stt=0x%x\n", status);
        return;
    } // if (id<1)

going_out:
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtDeviceFileCreate: PID=%d Failed (Invalid Handle)\n", (ULONG)ProcessId);
    WdfRequestComplete(Request, STATUS_INVALID_HANDLE);
}

/*
 Called when the last handle to a file object is closed.

 Releases the device that the file object owned. The order matters: the
 interface is marked as free last, so that a process that opens the same
 device while this function runs is refused until the FFB queues of the
 previous owner are purged, rather than having its own freshly started
 queues purged under its feet.

 IRQL: PASSIVE_LEVEL
*/
VOID vJoy_EvtFileCleanup(
    __in  WDFFILEOBJECT FileObject
)
{
    PFILEOBJECT_EXTENSION	pExtension = NULL;
    PRPDO_DEVICE_DATA		pParentRawDeviceContext = NULL;
    PDEVICE_EXTENSION		pDevContext = NULL;
    int						id;

    // Not pageable: raises to DISPATCH_LEVEL while it holds positionLock.

    if (!FileObject)
        return;

    pExtension = GetFileObjectContext(FileObject);
    if (!pExtension)
        return;

    id = pExtension->id;
    pParentRawDeviceContext = pExtension->pParentRawDeviceContext;
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtFileCleanup: entering with DevID=%d PID=%d\n", id, pExtension->CallingProcessId);

    // General purpose handle (or a handle that never owned a device): nothing to release
    if (!RAW_ID_IS_DEVICE(id) || !pParentRawDeviceContext || !pParentRawDeviceContext->hParentDevice) {
        pExtension->CallingProcessId = 0;
        return;
    }

    // Get the parent device context
    pDevContext = GetDeviceContext(pParentRawDeviceContext->hParentDevice);
    if (!pDevContext)
        return;

    // set FFB to false (purges the FFB queues of this device)
    FfbActiveSet(FALSE, id, pDevContext);

    WdfSpinLockAcquire(pDevContext->positionLock);

    // Remove record of this file object
    if (pDevContext->DeviceFileObject[id - 1] == FileObject)
        pDevContext->DeviceFileObject[id - 1] = NULL;

    // Reset the ID of the calling process
    pExtension->CallingProcessId = 0;

    // Remove id in file object context space and free the interface
    pExtension->id = 0;
    pParentRawDeviceContext->UsedInterfacesMask &= (USHORT)~RAW_ID_MASK(id);

    WdfSpinLockRelease(pDevContext->positionLock);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy_EvtFileCleanup: exiting\n");
}


/*
 Enables or disables the FFB machinery of device id (1-based).

 IRQL: <= DISPATCH_LEVEL (called at PASSIVE_LEVEL from file create/cleanup)
*/
VOID FfbActiveSet(
    BOOLEAN active,
    int id,
    PDEVICE_EXTENSION    pDevContext
)
{
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_FFB, "FfbActiveSet: entering with id=%d active=%d\n", id, active);

    // Check id
    if (!pDevContext || !RAW_ID_IS_DEVICE(id)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_FFB, "FfbActiveSet: wrong id=%d\n", id);
        return;
    }

    // The queues are created in EvtDeviceAdd; without them there is no FFB
    if (!pDevContext->FfbReadQ[id - 1] || !pDevContext->FfbWriteQ[id - 1]) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_FFB, "FfbActiveSet: no FFB queues for id=%d\n", id);
        return;
    }

    // Has there been a change? if not do nothing
    // NO
    if ((active ? TRUE : FALSE) == (pDevContext->FfbEnable[id-1] ? TRUE : FALSE)) {
        TraceEvents(TRACE_LEVEL_VERBOSE, DBG_FFB, "FfbActiveSet: no changes, leaving\n");
        return;
    }

    // YES
    if (active) { // FFB Activated
        ////////////  ReadQ /////////////////////////////////////////
        // Start queue
        WdfIoQueueStart(pDevContext->FfbReadQ[id - 1]);

        ////////////  WriteQ /////////////////////////////////////////
        // Start queue
        WdfIoQueueStart(pDevContext->FfbWriteQ[id - 1]);

        // Mark FFB as active
        pDevContext->FfbEnable[id-1] = TRUE;
        TraceEvents(TRACE_LEVEL_VERBOSE, DBG_FFB, "FfbActiveSet: FFB enabled for id=%d\n", id);
    } else { // FFB Deactivated
        pDevContext->FfbEnable[id-1] = FALSE;

        // Purge queues
        WdfIoQueuePurge(pDevContext->FfbWriteQ[id - 1], NULL, NULL);
        WdfIoQueuePurge(pDevContext->FfbReadQ[id - 1], NULL, NULL);
        TraceEvents(TRACE_LEVEL_VERBOSE, DBG_FFB, "FfbActiveSet: FFB disabled for id=%d\n", id);
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_FFB, "FfbActiveSet: exiting\n");
}


BOOLEAN FfbActiveGet(
    int    			   	 id,
    PDEVICE_EXTENSION    pDevContext
)
{
    BOOLEAN ffbEnabled;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_FFB, "FfbActiveGet: entering with id=%d\n", id);

    // Check id
    if (!pDevContext || !RAW_ID_IS_DEVICE(id)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_FFB, "FfbActiveGet: wrong id=%d\n", id);
        return FALSE;
    }

    ffbEnabled = pDevContext->FfbEnable[id - 1];
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_FFB, "FfbActiveGet: exiting id=%d enabled=%d\n", id, ffbEnabled);

    return ffbEnabled;
}


// Extract the device id of the current device from the request
// Return id:
//  0            - general purpose handle (not tied to a device)
//  1..16        - device id
//  0xFFFF       - error (no file object) or id out of range
// The second parameter is not used (kept for source compatibility).
USHORT GetIdFromRawPdoRequest(
    WDFREQUEST    Request,
    PVOID pExt
)
{
    WDFFILEOBJECT FileObj = NULL;
    PFILEOBJECT_EXTENSION pExtension = NULL;
    int id;

    UNREFERENCED_PARAMETER(pExt);

    // Get the context, id and the status
    FileObj = WdfRequestGetFileObject(Request);
    if (!FileObj)
        return RAW_ID_INVALID;

    pExtension = GetFileObjectContext(FileObj);
    if (!pExtension)
        return RAW_ID_INVALID;

    id = pExtension->id;
    if (id < 0 || id > VJOY_MAX_N_DEVICES)
        return RAW_ID_INVALID;

    return (USHORT)id;
}

/*
    If id>0 then resets the values of the device's controls
    If id=0 then resets the values of the controls of all existing devices

    IRQL: PASSIVE_LEVEL (CalcInitValue reads the registry)
*/
NTSTATUS  ResetDevice(USHORT id, PDEVICE_EXTENSION pDevContext)
{
    DEVICE_INIT_VALS data_buf;
    USHORT index;

    // Sanity check
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "ResetDevice: DevID=%d\n", id);
    if (id > VJOY_MAX_N_DEVICES) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "ResetDevice: failed - id=%d out of range\n", id);
        return 	STATUS_NO_SUCH_DEVICE;
    };

    // Test the Device context
    if (!pDevContext) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "ResetDevice: failed - pDevContext is NULL\n");
        return STATUS_UNSUCCESSFUL;
    };

    RtlZeroMemory(&data_buf, sizeof(data_buf));

    // If the device is the hard-coded device then call InitializeDefaultDev(devContext)
    // If this is a user configured se of devices call InitializeDev with a mask
    if (pDevContext->isHardcodedDevice) {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "ResetDevice: Initializing hard-coded device\n");
        CalcInitValue(0, &data_buf);
        if (id)
            ResetDeviceControls(id, pDevContext, &data_buf);
        else
            for (index = 0; index<VJOY_MAX_N_DEVICES; index++)
                ResetDeviceControls(index+1, pDevContext, &data_buf);
    } else {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "ResetDevice: Initializing device:%d\n", id);
        if (id) {
            CalcInitValue(id, &data_buf);
            ResetDeviceControls(id, pDevContext, &data_buf);
        } else
            for (index = 0; index < VJOY_MAX_N_DEVICES; index++) {
                RtlZeroMemory(&data_buf, sizeof(data_buf));
                CalcInitValue(index + 1, &data_buf);
                ResetDeviceControls(index + 1, pDevContext, &data_buf);
            }
    };

    return 	STATUS_SUCCESS;
}
