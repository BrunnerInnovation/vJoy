/*++

Copyright (c) Shaul Eizikovich.  All rights reserved.

    THIS CODE AND INFORMATION IS PROVIDED "AS IS" WITHOUT WARRANTY OF ANY
    KIND, EITHER EXPRESSED OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
    IMPLIED WARRANTIES OF MERCHANTABILITY AND/OR FITNESS FOR A PARTICULAR
    PURPOSE.

Module Name:

    driver.c

Abstract:

    Code for main entry point of KMDF driver

Author:
    Shaul Eizikovich

Environment:

    kernel mode only

Note: Based of Microsoft sample: %PROJECT_ROOT%\hid\hidusbfx2\sys\driver.c

--*/

#include <vjoy.h>
#include <string.h>
#include <stdlib.h>
#include <rawpdo.h>




#if defined(EVENT_TRACING)
//
// The trace message header (.tmh) file must be included in a source file
// before any WPP macro calls and after defining a WPP_CONTROL_GUIDS
// macro (defined in toaster.h). During the compilation, WPP scans the source
// files for DoTraceMessage() calls and builds a .tmh file which stores a unique
// data GUID for each message, the text resource string for each message,
// and the data types of the variables passed in for each message.  This file
// is automatically generated and used during post-processing.
//
#include "driver.tmh"
#else
ULONG DebugLevel = TRACE_LEVEL_VERBOSE;
ULONG DebugFlag = 0xff;
#endif

#ifdef ALLOC_PRAGMA
#pragma alloc_text( INIT, DriverEntry )
#pragma alloc_text( PAGE, vJoyEvtDeviceAdd)
//#pragma alloc_text( PAGE, vJoyEvtDriverContextCleanup)
#endif


NTSTATUS
DriverEntry(
    __in PDRIVER_OBJECT  DriverObject,
    __in PUNICODE_STRING RegistryPath
)
/*++

Routine Description:

    Installable driver initialization entry point.
    This entry point is called directly by the I/O system.

Arguments:

    DriverObject - pointer to the driver object

    RegistryPath - pointer to a unicode string representing the path,
                   to driver-specific key in the registry.

Return Value:

    STATUS_SUCCESS if successful,
    STATUS_UNSUCCESSFUL otherwise.

--*/
{

    NTSTATUS				status = STATUS_SUCCESS;
    WDF_DRIVER_CONFIG		config;
    //WDF_OBJECT_ATTRIBUTES	attributes;
    WDFDRIVER				hDriver;

    //
    // Initialize WPP Tracing
    //
    WPP_INIT_TRACING(DriverObject, RegistryPath);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoy Driver Built %s %s\n", __DATE__, __TIME__);
    // KdBreakPoint(); Break at the entry point to the driver, use for debug only

    // To build a single driver binary that runs both in Windows 8 and in earlier versions of Windows, use the POOL_NX_OPTIN opt-in mechanism. 
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    //
    //// Create a framework driver object to represent our driver.
    //
    //   Register AddDevice callback function
    //
    WDF_DRIVER_CONFIG_INIT(&config, vJoyEvtDeviceAdd);
    //
    //   Register a cleanup callback so that we can call WPP_CLEANUP when
    //   the framework driver object is deleted during driver unload.
    //

    //WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    //attributes.EvtCleanupCallback = vJoyEvtDriverContextCleanup;

    // Driver and its decendents are set to execute at PASSIVE_LEVEL
    // This will make the synchronization of the event handlers simpler

    //attributes.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfDriverCreate(DriverObject,
                             RegistryPath,
                             /*&attributes*/ WDF_NO_OBJECT_ATTRIBUTES,
                             &config,
                             &hDriver);
    if (!NT_SUCCESS(status)) {
        KdPrint(("WdfDriverCreate failed with status 0x%x\n", status));
        LogEventWithStatus(ERRLOG_DRIVER_FAILED, L"WdfDriverCreate", DriverObject, status);
        return status;
    };

    // Since there is only one control-device for all the instances
    // of the physical device, we need an ability to get to particular instance
    // of the device in our FilterEvtIoDeviceControlForControl. For that we
    // will create a collection object and store filter device objects.        
    // The collection object has the driver object as a default parent.
    //
    status = WdfCollectionCreate(WDF_NO_OBJECT_ATTRIBUTES, &vJoyDeviceCollection);
    if (!NT_SUCCESS(status)) {
        KdPrint(("WdfCollectionCreate failed with status 0x%x\n", status));
        LogEventWithStatus(ERRLOG_DRIVER_FAILED, L"WdfCollectionCreate", DriverObject, status);
        return status;
    }


    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &vJoyDeviceCollectionLock);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "WdfWaitLockCreate(vJoyDeviceCollectionLock) failed with status 0x%x\n", status);
        LogEventWithStatus(ERRLOG_DRIVER_FAILED, L"WdfWaitLockCreate (1)", DriverObject, status);
        return status;
    }

    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &g_DeviceCounterLock);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "WdfWaitLockCreate(g_DeviceCounterLock) failed with status 0x%x\n", status);
        LogEventWithStatus(ERRLOG_DRIVER_FAILED, L"WdfWaitLockCreate (2)", DriverObject, status);
        return status;
    }

    // Reset device counter to 0
    if (-1 > DeviceCount(FALSE, 0)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "DeviceCount initialization failed\n");
        LogEvent(ERRLOG_DRIVER_FAILED1, NULL, DriverObject);
        return STATUS_DRIVER_INTERNAL_ERROR;
    }

    LogEvent(ERRLOG_DRIVER_INSTALLED, NULL, DriverObject);
    return status;
}


NTSTATUS
vJoyEvtDeviceAdd(
    IN WDFDRIVER       Driver,
    IN PWDFDEVICE_INIT DeviceInit
)
/*++
Routine Description:

    vJoyEvtDeviceAdd is called by the framework in response to AddDevice
    call from the PnP manager. We create and initialize a WDF device object to
    represent a new instance of vJoy device.

Arguments:

    Driver - Handle to a framework driver object created in DriverEntry

    DeviceInit - Pointer to a framework-allocated WDFDEVICE_INIT structure.

Return Value:

    NTSTATUS

--*/
{
    NTSTATUS                      status = STATUS_SUCCESS;
    WDF_IO_QUEUE_CONFIG           queueConfig;
    WDF_OBJECT_ATTRIBUTES         attributes, FfbQueueAttribs;
    WDFDEVICE                     hDevice;
    PDEVICE_EXTENSION             devContext = NULL;
    WDFQUEUE                      queue;
    //WDF_PNPPOWER_EVENT_CALLBACKS  pnpPowerCallbacks;
    WDF_TIMER_CONFIG              timerConfig;
    DECLARE_CONST_UNICODE_STRING(CompatId, COMPATIBLE_DEVICE_ID);
    DECLARE_CONST_UNICODE_STRING(DeviceId, VJOY_DEVICE_ID);
    DECLARE_CONST_UNICODE_STRING(InstanceId, VJOY_INSTANCE_ID);
    //WDFSTRING  stringHandle = NULL;
    //UNICODE_STRING uStr;
    //TCHAR						DeviceName[100];
    LONG						SerialNumber = -1;
    PDEVICE_OBJECT				fdoDeviceObject = NULL;
    WDF_IO_TARGET_OPEN_PARAMS	openParams;
    WDFIOTARGET					ioTarget;
    PFFB_QUEUE_EXTENSION		queueContext = NULL;
    int 						i;

    UNREFERENCED_PARAMETER(Driver);

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "vJoyEvtDeviceAdd: entering\n");
    //KdBreakPoint();


    ////////////////////////////////////////////////////////////////////////////////////
    //
    // Test is another device is already installed by quering the registry
    // If installed, just quit
    //
    // Get the HW Registry key (e.g. [HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\Root\HIDCLASS\0000])
    // If the serial number as indicated by the leaf-key (Here it is '0000') is zero then 
    // do create a device object. Otherwose just quit
    //
#if 0
    status = GetHwKeySerialNumber(DeviceInit, &SerialNumber);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "GetHwKeySerialNumber failed with status code 0x%x\n", status);
        return status;
    }
    if (SerialNumber > 0) {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_PNP, "GetHwKeySerialNumber returned Serial Number %d - vJoyEvtDeviceAdd aborting\n", SerialNumber);
        return STATUS_UNSUCCESSFUL;
    }
#else
    SerialNumber = DeviceCount(TRUE, 1);
    if (-1 > SerialNumber) {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_PNP, "vJoyEvtDeviceAdd: DeviceCount Failed- aborting\n");
        return STATUS_UNSUCCESSFUL;
    }
    //if (SerialNumber>0)
    //{
    //	TraceEvents(TRACE_LEVEL_WARNING, DBG_PNP, "DeviceCount returned Serial Number %d- vJoyEvtDeviceAdd aborting\n", SerialNumber);
    //	DeviceCount(TRUE, -1);
    //	return STATUS_UNSUCCESSFUL;
    //}
#endif

    //
    ////////////////////////////////////////////////////////////////////////////////////


    //
    // Tell framework this is a filter driver. Filter drivers by default are  
    // not power policy owners. This works well for this driver because
    // HIDclass driver is the power policy owner for HID minidrivers.
    //
    WdfFdoInitSetFilter(DeviceInit);

    // Child device's compatible ID is "hid_device_system_game"
    // Additional ones may be added below
    status = WdfPdoInitAddCompatibleID(DeviceInit, &CompatId);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_PNP, "vJoyEvtDeviceAdd: WdfPdoInitAddCompatibleID failed with status code 0x%x\n", status);
        LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfPdoInitAddCompatibleID", NULL, status);
    }

    status = WdfPdoInitAssignDeviceID(DeviceInit, &DeviceId);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_PNP, "vJoyEvtDeviceAdd: WdfPdoInitAssignDeviceID failed with status code 0x%x\n", status);
        LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfPdoInitAssignDeviceID", NULL, status);
    }

    status = WdfPdoInitAssignInstanceID(DeviceInit, &InstanceId);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_PNP, "vJoyEvtDeviceAdd: WdfPdoInitAssignInstanceID failed with status code 0x%x\n", status);
        LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfPdoInitAssignInstanceID", NULL, status);
    }

    //WdfDeviceInitAssignSDDLString(DeviceInit,
    //                                       &SDDL_DEVOBJ_SYS_ALL_ADM_RWX_WORLD_R_RES_R);



    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DEVICE_EXTENSION);
    attributes.EvtCleanupCallback = (PFN_WDF_OBJECT_CONTEXT_CLEANUP)vJoyEvtDeviceContextCleanup; // See https://social.msdn.microsoft.com/Forums/en-US/ba0e4557-05a7-42a0-a960-cf2ded57ecfb/driver-analysis-undocumented-warning-c28118?forum=wdk

#if 0
    // Test with PNP requests
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPowerCallbacks);
    pnpPowerCallbacks.EvtDeviceReleaseHardware = vJoyEvtDeviceReleaseHardware;
    pnpPowerCallbacks.EvtDevicePrepareHardware = vJoyEvtDevicePrepareHardware;
    pnpPowerCallbacks.EvtDeviceSelfManagedIoFlush = vJoyEvtDeviceSelfManagedIoFlush;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpPowerCallbacks);

    // Test with PNP State Machine requests
    WdfDeviceInitRegisterPnpStateChangeCallback(DeviceInit, WdfDevStatePnpStopped, vJoyEvtDevicePnpStateChange, StateNotificationAllStates);

#endif // 0

    //
    // Create a framework device object.This call will in turn create
    // a WDM device object, attach to the lower stack, and set the
    // appropriate flags and attributes.
    //
    status = WdfDeviceCreate(&DeviceInit, &attributes, &hDevice);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfDeviceCreate failed with status code 0x%x\n", status);
        LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfDeviceCreate", NULL, status);
        return status;
    }

    // Get the pointer to the device context structure of type DEVICE_EXTENSION
    devContext = GetDeviceContext(hDevice);
    InitializeDeviceContext(devContext);

    ///////////////  Create Lock Objects ///////////////////////////////////////////
    // Create a spin lock that will be used to synch access to positions[i] and to
    // the rest of the per-device state (see DEVICE_EXTENSION::positionLock).
    // A spin lock, because that state is also used at DISPATCH_LEVEL by the
    // read-report timer.
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = hDevice;
    status = WdfSpinLockCreate(&attributes, &(devContext->positionLock));
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "vJoyEvtDeviceAdd: WdfSpinLockCreate failed 0x%x\n", status);
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfSpinLockCreate", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        return status;
    }

    // Create a wait lock that serializes the (re)configuration of the device
    // set when hidclass asks for the descriptors (PASSIVE_LEVEL only).
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = hDevice;
    status = WdfWaitLockCreate(&attributes, &(devContext->configLock));
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "vJoyEvtDeviceAdd: WdfWaitLockCreate failed 0x%x\n", status);
        LogEventWithStatus(ERRLOG_RAW_DEV_FAILED, L"WdfWaitLockCreate", WdfDriverWdmGetDriverObject(WdfGetDriver()), status);
        return status;
    }

    InitializeDefaultDev(devContext);

    ///////////// Default queue that handles Internal Device Control IRPs ////////////////////
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoInternalDeviceControl = vJoyEvtInternalDeviceControl;

    status = WdfIoQueueCreate(hDevice, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &queue);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfIoQueueCreate failed to create Internal Device Control Queue 0x%x\n", status);
        LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfIoQueueCreate (1)", WdfDeviceWdmGetDeviceObject(hDevice), status);
        return status;
    }
    /////////////////////////////////////////////////////////////////////////////////////////

    /////////////////////////////////////////////////////////////////////////////////////////
    //
    // Register a manual I/O queue for handling Interrupt Message Read Requests.
    // This queue will be used for storing Requests that need to wait for an
    // interrupt to occur before they can be completed.
    //
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);

    //
    // This queue is used for requests that dont directly access the device. The
    // requests in this queue are serviced only when the device is in a fully
    // powered state and sends an interrupt. So we can use a non-power managed
    // queue to park the requests since we dont care whether the device is idle
    // or fully powered up.
    //
    queueConfig.PowerManaged = WdfFalse/*WdfTrue*/;
    status = WdfIoQueueCreate(hDevice, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &devContext->ReadReportMsgQueue);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfIoQueueCreate failed 0x%x\n", status);
        LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfIoQueueCreate (2)", WdfDeviceWdmGetDeviceObject(hDevice), status);
        return status;
    }
    /////////////////////////////////////////////////////////////////////////////////////////

    ///////////////////////////////////////// FFB ///////////////////////////////////////
    //

    //
    // Register a manual I/O queue for handling Interrupt Message Write and Set Feature Requests.
    // This queue will be used for storing Requests that need to wait for an application to read them
    // They are written to the driver by the client application (DirectInput)
    //

    // Initialize the FFB enable-bit of all joysticks - Disable them all
    FfbDisableAll(devContext);


    // Create a set of FFB manual Write queues
    WDF_OBJECT_ATTRIBUTES_INIT(&FfbQueueAttribs);
    WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&FfbQueueAttribs, FFB_QUEUE_EXTENSION);
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);
    queueConfig.PowerManaged = WdfFalse/*WdfTrue*/;

    // For each device, create a Write Queue, initialize its context space and assign notification
    for (i = 0; i < VJOY_MAX_N_DEVICES; i++) {
        status = WdfIoQueueCreate(hDevice, &queueConfig, &FfbQueueAttribs, &devContext->FfbWriteQ[i]);
        if (!NT_SUCCESS(status)) {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfIoQueueCreate failed[id=%d] 0x%x\n", i+1, status);
            LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfIoQueueCreate (3)", WdfDeviceWdmGetDeviceObject(hDevice), status);
            return status;
        };

        // Get the context space of the new queue
        queueContext = GetFfbQueuContext(devContext->FfbWriteQ[i]);
        if (queueContext) {
            queueContext->DeviceID = i + 1;
            queueContext->isRead = FALSE;
        }


        // Register a Notification function for this queue
        // Whenever a the queue is ready this function starts
        status = WdfIoQueueReadyNotify(devContext->FfbWriteQ[i], FfbNotifyWrite, devContext);
        if (!NT_SUCCESS(status)) {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfIoQueueReadyNotify failed[id=%d] 0x%x\n", i+1, status);
            LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfIoQueueReadyNotify (Write)", WdfDeviceWdmGetDeviceObject(hDevice), status);
            return status;
        }

    } // For each device, create a Write Queue, initialize its context space and assign notification

    // Register a manual I/O queue for handling Interrupt Messages GET_FFB_DATA
    // This queue will be used for storing Requests that need to wait until FFB data is available
    //
    // Create a set of FFB manual Read queues
    WDF_OBJECT_ATTRIBUTES_INIT(&FfbQueueAttribs);
    WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&FfbQueueAttribs, FFB_QUEUE_EXTENSION);
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);
    queueConfig.PowerManaged = WdfFalse/*WdfTrue*/;

    for (i = 0; i < VJOY_MAX_N_DEVICES; i++) {
        status = WdfIoQueueCreate(hDevice, &queueConfig, &FfbQueueAttribs, &devContext->FfbReadQ[i]);
        if (!NT_SUCCESS(status)) {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfIoQueueCreate failed[id=%d] 0x%x\n", i+1, status);
            LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfIoQueueCreate (3)", WdfDeviceWdmGetDeviceObject(hDevice), status);
            return status;
        }

        // Get the context space of the new queue
        queueContext = GetFfbQueuContext(devContext->FfbReadQ[i]);
        if (queueContext) {
            queueContext->DeviceID = i + 1;
            queueContext->isRead = TRUE;
        }


        // Register a Notification function for this queue
        // Whenever a the queue is ready this function starts
        status = WdfIoQueueReadyNotify(devContext->FfbReadQ[i], FfbNotifyRead, devContext);
        if (!NT_SUCCESS(status)) {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfIoQueueReadyNotify failed[id=%d] 0x%x\n", i+1, status);
            LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfIoQueueReadyNotify (Read)", WdfDeviceWdmGetDeviceObject(hDevice), status);
            return status;
        }
    } 	// For each device, create a Read Queue, initialize its context space and assign notification

    // A single contemporary inter-queue transfer per device is ensured by the
    // lock-free gate DEVICE_EXTENSION::FfbXferBusy (see FfbKickTransfer): there
    // is no lock object to create here.

    /////////////////////////////////////////////////////////////////////////////////////////

    ///////////////////////////////////////  Raw PDO ///////////////////////////////////////
    //
    //
    // create and open an I/O target that represents the parent bus FDO

    // Step 1. Get a pointer to the WDM device object for parent bus	
    fdoDeviceObject = WdfDeviceWdmGetDeviceObject(hDevice); // Parent bus FDO

    //Step 2. Create the I/O target object.
    status = WdfIoTargetCreate(hDevice, WDF_NO_OBJECT_ATTRIBUTES, &ioTarget);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfIoTargetCreate failed status:0x%x\n", status);
        LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfIoTargetCreate", fdoDeviceObject, status);
        return status;
    }

    //Step 3. Initialize the open params structure.
    WDF_IO_TARGET_OPEN_PARAMS_INIT_EXISTING_DEVICE(&openParams, fdoDeviceObject);

    //Step 4. Open the I/O target.
    status = WdfIoTargetOpen(ioTarget, &openParams);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfIoTargetOpen failed status:0x%x\n", status);
        LogEventWithStatus(ERRLOG_DEVICE_FAILED, L"WdfIoTargetOpen", fdoDeviceObject, status);
        return status;
    }

    //Step 5. Save the I/O target handle.
    devContext->IoTargetToSelf = ioTarget;

    //
    //
    //
    // Create a RAW pdo so we can provide a sideband communication with
    // the application. Please note that not filter drivers desire to
    // produce such a communication and not all of them are contrained
    // by other filter above which prevent communication thru the device
    // interface exposed by the main stack. So use this only if absolutely
    // needed. Also look at the toaster filter driver sample for an alternate
    // approach to providing sideband communication.
    //
    status = vJoy_CreateRawPdo(hDevice, SerialNumber);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: vJoy_CreateRawPdo failed status:0x%x\n", status);
    }

    //
    /////////////////////////////////////////////////////////////////////////////////////////

    /////////////////////////////////////////////////////////////////////////////////////////
    //
    //	Create a timer that completes IOCTL_HID_READ_REPORT pending requests
    //	Calback function will be called by this timer every VJOY_READ_REPORT_PERIOD (=500) mS
    //
    WDF_TIMER_CONFIG_INIT(&timerConfig, vJoyEvtTimerFunction);
    timerConfig.AutomaticSerialization = FALSE;
    timerConfig.Period = VJOY_READ_REPORT_PERIOD;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = hDevice;
    status = WdfTimerCreate(&timerConfig, &attributes, &(devContext->timerHandle));
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "vJoyEvtDeviceAdd: WdfTimerCreate failed status:0x%x\n", status);
        return status;
    }
    // Temporarily remove the timer - this will disable the periodic data update
    WdfTimerStart(devContext->timerHandle, 100);
    /////////////////////////////////////////////////////////////////////////////////////////

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "vJoyEvtDeviceAdd: exiting\n");


    LogEvent(ERRLOG_DEVICE_ADDED, NULL, fdoDeviceObject);
    return status;
}

VOID
vJoyEvtTimerFunction(
    IN WDFTIMER  Timer
)
/*++

Routine Description:

    This function gets called periodically to complete IOCTL_HID_READ_REPORT pending requests

Arguments:

    Timer - Handle to a framework timer object.

Return Value:

    none

--*/
{
    //
    // Safety net only: position data is normally handed to hidclass as soon
    // as the feeder loads it (LOAD_POSITIONS) or as soon as hidclass sends
    // its next read (IOCTL_HID_READ_REPORT).
    //
    // Every device is examined on every tick. It used to be one device per
    // tick, which could delay a report by 16 timer periods.
    //
    // IRQL: DISPATCH_LEVEL (timer DPC)
    //
    vJoyCompleteReadyReports((WDFDEVICE)WdfTimerGetParentObject(Timer));
}

VOID
vJoyCompleteReadyReports(
    WDFDEVICE Device
)
/*++

Routine Description

    Completes one pending IOCTL_HID_READ_REPORT for every device whose position
    data is marked as ready, for as long as hidclass has read requests pending.

    The scan starts at a different device every time so that a device that is
    updated very often cannot keep the others from being reported.

    IRQL: <= DISPATCH_LEVEL

Arguments:

    Device - Handle to a framework device (the FDO).

Return Value:

    None.

--*/
{
    PDEVICE_EXTENSION   pDevContext = NULL;
    ULONG               start;
    ULONG               k;
    UCHAR               id;

    if (!Device)
        return;

    pDevContext = GetDeviceContext(Device);
    if (!pDevContext)
        return;

    start = (ULONG)InterlockedIncrement(&pDevContext->ReadScanNext);

    for (k = 0; k < VJOY_MAX_N_DEVICES; k++) {
        id = (UCHAR)(((start + k) % VJOY_MAX_N_DEVICES) + 1);

        // Cheap test without the lock; vJoyCompleteReadReport tests again under it
        if (!pDevContext->PositionReady[id - 1])
            continue;

        // No read request pending: nothing more can be delivered now
        if (vJoyCompleteReadReport(Device, id) == STATUS_NO_MORE_ENTRIES)
            break;
    }
}

#if 0
/*
 NOT USED!
 Has been deferred to user code handling.
*/
NTSTATUS
vJoyCompleteWriteReport(
    WDFREQUEST request
)
{
    NTSTATUS	status = STATUS_SUCCESS;
    ULONG		bytesToCopy = 0;
    size_t		bytesReturned = 0;
    UCHAR		ucBuffer[20] = { 0 };
    WDF_REQUEST_PARAMETERS Parameters;
    PHID_XFER_PACKET transferPacket = NULL;
    UCHAR		EffectBlockIndex = 0;
    short		Magnitude = 0;


    WDF_REQUEST_PARAMETERS_INIT(&Parameters);
    WdfRequestGetParameters(request, &Parameters);
    bytesToCopy = (ULONG)Parameters.Parameters.DeviceIoControl.InputBufferLength;

    transferPacket = (PHID_XFER_PACKET)WdfRequestWdmGetIrp(request)->UserBuffer;

    if (transferPacket == NULL) {
        status = STATUS_INVALID_DEVICE_REQUEST;
        return status;
    };

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoyCompleteWriteReport: entering with reportId=%d\n", transferPacket->reportId);

    // Switch By report ID
    switch (transferPacket->reportId) {
        case 1:
            break;
        case 2:
            break;
        case 5:
            EffectBlockIndex = ((PUCHAR)(transferPacket->reportBuffer))[1];
            Magnitude = ((short*)(transferPacket->reportBuffer))[1];
            break;
        default:
            break;
    }; // End switch

    if (bytesToCopy)
        status = WdfRequestRetrieveInputBuffer(request, bytesToCopy, (PVOID*)&ucBuffer, &bytesReturned);
    WdfRequestCompleteWithInformation(request, status, bytesReturned);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "vJoyCompleteWriteReport: exiting with stt=0x%d\n", status);

    return status;
}
#endif

#if 0
NTSTATUS
vJoyWriteReport(
    IN WDFDEVICE device,
    IN WDFREQUEST Request
)
{
    PDEVICE_EXTENSION   pDevContext = NULL;
    NTSTATUS            status = STATUS_SUCCESS;
    //WDFQUEUE			WriteQueue = NULL;
    PHID_XFER_PACKET	transferPacket = NULL;
    WDFREQUEST			FfbRequest = NULL;
    PVOID				ForceFeedbackBuffer = NULL;
    size_t				bytesReturned = 0;


    // Get the device context area - this is the starting point
    pDevContext = GetDeviceContext(device);
    if (!pDevContext)
        return STATUS_INVALID_PARAMETER;


    // Get the FFB data from the request
    transferPacket = (PHID_XFER_PACKET)WdfRequestWdmGetIrp(Request)->UserBuffer;
    if (transferPacket == NULL) {
        status = STATUS_INVALID_DEVICE_REQUEST;
        WdfRequestComplete(FfbRequest, status);
        return status;
    };


    status = WdfRequestRetrieveOutputBuffer(FfbRequest, transferPacket->reportBufferLen, &ForceFeedbackBuffer, &bytesReturned);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(FfbRequest, status);
        return status;
    }

    // Copy the report to target read queue
    memcpy(ForceFeedbackBuffer, transferPacket->reportBuffer, transferPacket->reportBufferLen);
    WdfRequestCompleteWithInformation(FfbRequest, status, bytesReturned);

    return status;
}


#endif // 0

NTSTATUS
vJoyCompleteReadReport(
    WDFDEVICE Device,
    UCHAR id
)
/*++

Routine Description

    This method handles the completion of the pended request for the
    IOCTL_HID_READ_REPORT
    If there is a pending requests it passes the joystick position to the calling
    driver encapsulated in a HID_INPUT_REPORT structure.

    HOT PATH: called for every feeder update. No allocation; the report is
    written straight into the buffer of hidclass under one spin lock, and the
    request is completed after the lock is released.

    It may run at the same time on several processors (feeder thread, timer
    DPC, arrival of a read request). Taking a request from the queue is atomic,
    and the "ready" flag of the device is tested and cleared under the lock, so
    a report is delivered once. A read request that turns out not to be needed
    is put back at the head of its queue; it is never completed with an error
    just because another processor delivered the data first.

    IRQL: <= DISPATCH_LEVEL

Arguments:

    Device - Handle to a framework device.
    id - Device id (1-based).

Return Value:

    STATUS_SUCCESS                  a read request was completed with the data
    STATUS_INVALID_PARAMETER        bad device handle or id
    STATUS_INVALID_DEVICE_REQUEST   no new data for this device
    STATUS_NO_SUCH_DEVICE           device is not implemented
    STATUS_NO_MORE_ENTRIES          hidclass has no read request pending
    other                           failure of the framework

--*/
{
    NTSTATUS             status = STATUS_SUCCESS;
    NTSTATUS             requeueStatus;
    WDFREQUEST           request;
    PDEVICE_EXTENSION    pDevContext = NULL;
    size_t               bytesReturned = 0;
    PHID_INPUT_REPORT    HidReport = NULL;

    if (!Device || id < 1 || id > VJOY_MAX_N_DEVICES)
        return STATUS_INVALID_PARAMETER;

    pDevContext = GetDeviceContext(Device);
    if (!pDevContext || !pDevContext->positionLock || !pDevContext->ReadReportMsgQueue)
        return STATUS_INVALID_PARAMETER;

    // Test if device "Dirty bit" is set - if not, return STATUS_INVALID_DEVICE_REQUEST
    // Dirty Bit is set when new data is loaded to the position structure of a vJoy device
    // and reset after data was read.
    // This is only a cheap early exit; the authoritative test is made under
    // the lock in vJoyGetPositionData().
    if (!pDevContext->PositionReady[id - 1])
        return STATUS_INVALID_DEVICE_REQUEST;

    //
    // Check if there are any pending requests in the Read Report Interrupt Message Queue.
    // If a request is found then complete the pending request.
    //
    status = WdfIoQueueRetrieveNextRequest(pDevContext->ReadReportMsgQueue, &request);
    if (!NT_SUCCESS(status)) {
        if (status != STATUS_NO_MORE_ENTRIES)
            TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL, "WdfIoQueueRetrieveNextRequest status %08x\n", status);
        return status;
    }

    //
    // IOCTL_HID_READ_REPORT is METHOD_NEITHER so WdfRequestRetrieveOutputBuffer
    // will correctly retrieve buffer from Irp->UserBuffer. Remember that
    // HIDCLASS provides the buffer in the Irp->UserBuffer field
    // irrespective of the ioctl buffer type. However, framework is very
    // strict about type checking. You cannot get Irp->UserBuffer by using
    // WdfRequestRetrieveOutputMemory if the ioctl is not a METHOD_NEITHER
    // internal ioctl.
    //
    status = WdfRequestRetrieveOutputBuffer(request, sizeof(HID_INPUT_REPORT), (PVOID*)&HidReport, &bytesReturned);
    if (NT_SUCCESS(status) && (!HidReport || bytesReturned < sizeof(HID_INPUT_REPORT)))
        status = STATUS_BUFFER_TOO_SMALL;
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTL,
                    "WdfRequestRetrieveOutputBuffer failed with status: 0x%x\n", status);
        WdfRequestComplete(request, status);
        return status;
    }

    // Copy the data stored in the Device Context into the the output buffer
    status = vJoyGetPositionData(HidReport, pDevContext, id, bytesReturned);
    if (!NT_SUCCESS(status)) {
        // Nothing to report after all (another processor delivered the data
        // first, or the device was removed): the read request goes back to
        // wait for the next update.
        requeueStatus = WdfRequestRequeue(request);
        if (!NT_SUCCESS(requeueStatus))
            WdfRequestComplete(request, requeueStatus);
        return status;
    }

    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, bytesReturned);

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_IOCTL, "vJoyCompleteReadReport: exiting with stt=0x%x\n", status);

    return STATUS_SUCCESS;
}

/*++

Routine Description

    This method reads the joystick positions from the Device Context and
    writes it into the HID report. The "ready" flag of the device is tested
    and cleared in the same critical section as the copy.

    IRQL: <= DISPATCH_LEVEL

Arguments:

    HidReport - HID report to be sent as IOCTL_HID_READ_REPORT read buffer
                (non-paged buffer of hidclass)
    pDevContext - Pointer to Device Context
    id - Device id (1-based)
    size - Size of the buffer at HidReport, in bytes

Return Value:

    STATUS_SUCCESS if succeeded.
    STATUS_INVALID_PARAMETER if bad pointer or id
    STATUS_BUFFER_TOO_SMALL if the buffer does not hold a HID_INPUT_REPORT
    STATUS_NO_SUCH_DEVICE if the device is not implemented
    STATUS_INVALID_DEVICE_REQUEST if the device has no new data

--*/
NTSTATUS
vJoyGetPositionData(
    OUT HID_INPUT_REPORT* HidReport,
    IN DEVICE_EXTENSION* pDevContext,
    IN UCHAR				id, // ID is one-based
    IN size_t				size
)
{
    int i;
    PDEVICE_POSITION pos;

    if (!HidReport || !pDevContext || id > VJOY_MAX_N_DEVICES || id < 1)
        return STATUS_INVALID_PARAMETER;

    if (size < sizeof(HID_INPUT_REPORT))
        return STATUS_BUFFER_TOO_SMALL;

    // id is one-based
    i = id-1;

    WdfSpinLockAcquire(pDevContext->positionLock);

    pos = pDevContext->positions[i];
    if (!pos || !pDevContext->DeviceImplemented[i]) {
        WdfSpinLockRelease(pDevContext->positionLock);
        return STATUS_NO_SUCH_DEVICE;
    }

    if (!pDevContext->PositionReady[i]) {
        WdfSpinLockRelease(pDevContext->positionLock);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    HidReport->InputReport.CollectionId = id;
    HidReport->InputReport.bAxisX = pos->ValX;
    HidReport->InputReport.bAxisY = pos->ValY;
    HidReport->InputReport.bAxisZ = pos->ValZ;
    HidReport->InputReport.bAxisRX = pos->ValRX;
    HidReport->InputReport.bAxisRY = pos->ValRY;
    HidReport->InputReport.bAxisRZ = pos->ValRZ;
    HidReport->InputReport.bSlider = pos->ValSlider;
    HidReport->InputReport.bDial = pos->ValDial;

    HidReport->InputReport.bWheel = pos->ValWheel;
    HidReport->InputReport.bAccelerator = pos->ValAccelerator;
    HidReport->InputReport.bBrake = pos->ValBrake;
    HidReport->InputReport.bClutch = pos->ValClutch;
    HidReport->InputReport.bSteering = pos->ValSteering;
    HidReport->InputReport.bAileron = pos->ValAileron;
    HidReport->InputReport.bRudder = pos->ValRudder;
    HidReport->InputReport.bThrottle = pos->ValThrottle;

    HidReport->InputReport.bHats = pos->ValHats;
    HidReport->InputReport.bHatsEx1 = pos->ValHatsEx1;
    HidReport->InputReport.bHatsEx2 = pos->ValHatsEx2;
    HidReport->InputReport.bHatsEx3 = pos->ValHatsEx3;
    HidReport->InputReport.bButtons = (ULONG)pos->ValButtons;

    // Support 128 buttons
    HidReport->InputReport.bButtonsEx1 = (ULONG)pos->ValButtonsEx1;
    HidReport->InputReport.bButtonsEx2 = (ULONG)pos->ValButtonsEx2;
    HidReport->InputReport.bButtonsEx3 = (ULONG)pos->ValButtonsEx3;

    // Clear 'dearty bit'
    // This means that the data above has already been read and should not be read again
    pDevContext->PositionReady[i] = FALSE;

    WdfSpinLockRelease(pDevContext->positionLock);

    // The whole buffer is reported as written: do not leave stale bytes in
    // the part of it that lies beyond the report.
    if (size > sizeof(HID_INPUT_REPORT))
        RtlZeroMemory((PUCHAR)HidReport + sizeof(HID_INPUT_REPORT), size - sizeof(HID_INPUT_REPORT));

    return STATUS_SUCCESS;
}




VOID
vJoyEvtDriverContextCleanup(
    IN WDFOBJECT Driver
)
/*++
Routine Description:

    Free resources allocated in DriverEntry that are not automatically
    cleaned up framework.

Arguments:

    Driver - handle to a WDF Driver object.

Return Value:

    VOID.

--*/
{
    /*	_IRQL_requires_max_(1);
        PAGED_CODE ();
     */   // UNREFERENCED_PARAMETER(Driver);

    WPP_CLEANUP(WdfDriverWdmGetDriverObject(Driver));
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "Exit vJoyEvtDriverContextCleanup\n");
    LogEvent(ERRLOG_DRIVER_REMOVED, NULL, WdfDriverWdmGetDriverObject(Driver));
}


UCHAR GetDeviceCount(PWSTR RegistryPathStr)
{
    NTSTATUS				status = STATUS_SUCCESS;
    WDFKEY					SubKey, Key;
    ULONG					DeviceCount = 0;
    UNICODE_STRING			EnumUnStr, CountUnStr, RegistryPath;

    // Create a registry string


    // Get the driver registry key
    RtlInitUnicodeString(&RegistryPath, RegistryPathStr);
    status = WdfRegistryOpenKey(NULL, &RegistryPath, GENERIC_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "GetDeviceCount: WdfRegistryOpenKey[1] failed with status 0x%x\n", status);
        return 0;
    };

    // Get the driver ENUM registry key
    RtlInitUnicodeString(&EnumUnStr, L"Enum");
    status = WdfRegistryOpenKey(Key, &EnumUnStr, GENERIC_READ, WDF_NO_OBJECT_ATTRIBUTES, &SubKey);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "GetDeviceCount: WdfRegistryOpenKey[2] failed with status 0x%x\n", status);
        WdfRegistryClose(Key);
        return 0;
    };

    // Get the device count
    RtlInitUnicodeString(&CountUnStr, L"Count");
    status = WdfRegistryQueryULong(SubKey, &CountUnStr, &DeviceCount);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "GetDeviceCount: WdfRegistryQueryValue[2] failed with status 0x%x\n", status);
        WdfRegistryClose(Key);
        WdfRegistryClose(SubKey);
        return 0;
    };


    WdfRegistryClose(Key);
    WdfRegistryClose(SubKey);
    return (UCHAR)DeviceCount;
}


// Change counter value and return the previous counter value
//
// Relative: 
//	If TRUE then Value added (or subtructed if negative) to the previous value
//	If FALSE then Value replaces previous value
// Value:
//	See definition of Relative above
//
// Returns:
//	If success then returns the previous value.
//	If fails, returns -1;
//
int DeviceCount(BOOLEAN Relative, int Value)
{
    int PrevVal;
    NTSTATUS status = STATUS_SUCCESS;

    status = WdfWaitLockAcquire(g_DeviceCounterLock, NULL);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "DeviceCount failed with status code 0x%x\n", status);
        return -1;
    }

    PrevVal = g_DeviceCounter;
    if (Relative)
        g_DeviceCounter += Value;
    else
        g_DeviceCounter = Value;
    WdfWaitLockRelease(g_DeviceCounterLock);

    return PrevVal;
}

NTSTATUS GetHwKeyName(PWDFDEVICE_INIT  DeviceInit, PWCHAR HwKeyName)
{
    NTSTATUS				status = STATUS_SUCCESS;
    NTSTATUS				CloseHandle = STATUS_SUCCESS;
    WDFKEY					WdfHwKey;
    HANDLE					hHwKey;
    PKEY_BASIC_INFORMATION	infoHwKey;
    ULONG					Size;
    PWCHAR					backslash;

    // Get the WDFKEY of the HW Key for this device
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "GetHwKeyName calling WdfFdoInitOpenRegistryKey\n");
    status = WdfFdoInitOpenRegistryKey(DeviceInit, PLUGPLAY_REGKEY_DEVICE, GENERIC_READ, WDF_NO_OBJECT_ATTRIBUTES, &WdfHwKey);
    if (!NT_SUCCESS(status)) {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_PNP, "WdfFdoInitOpenRegistryKey failed with error %x\n", status);
        return status;
    };

    // Get the correspondig WDM handle
    hHwKey = WdfRegistryWdmGetHandle(WdfHwKey);
    DbgPrint("%p - Handle hHwKey for WdfHwKey\n", hHwKey);

    // Get the size of the name of the Device Parameters subkey under HW Key
    status = ZwQueryKey(hHwKey, KeyNameInformation, NULL, 0, &Size);
    if (STATUS_BUFFER_TOO_SMALL != status) {
        CloseHandle = ZwClose(hHwKey);
        hHwKey = NULL;
        DbgPrint("%p - Handle hHwKey was closed. Status %x [1]\n", hHwKey, CloseHandle);
        return status;
    }

    // Alocate buffer and get the name of the Device Parameters subkey under HW Key into it 
    infoHwKey = (PKEY_BASIC_INFORMATION)ExAllocatePoolWithTag(NonPagedPool, Size+1, 'AAA7');
    if (!infoHwKey)
        return STATUS_BUFFER_TOO_SMALL;

    status = ZwQueryKey(hHwKey, KeyNameInformation, infoHwKey, Size, &Size);
    if (!NT_SUCCESS(status)) {
        CloseHandle = ZwClose(hHwKey);
        hHwKey = NULL;
        DbgPrint("%p - Handle hHwKey was closed. Status %x [2]\n", hHwKey, CloseHandle);
        return status;
    }

    // Get the HW Key by going back one back-slash
    backslash = wcsrchr(infoHwKey->Name, L'\\');
    if (backslash)
        *backslash = L'\0';

    // Cleaning up, copying output string and out we go
    CloseHandle = ZwClose(hHwKey);
    hHwKey = NULL;
    //TraceEvents(TRACE_LEVEL_INFORMATION, DBG_PNP, "GetHwKeyName: HwKey Name is %s\n",infoHwKey->Name);
    status = RtlStringCbCopyW(HwKeyName, 2*(infoHwKey->NameLength), infoHwKey->Name);
    ExFreePoolWithTag(infoHwKey, 'AAA7');
    //if (!NT_SUCCESS(status))
    //{
    //	ZwClose(hHwKey);
    //	hHwKey = NULL;
    //}


    return status;

}

NTSTATUS GetHwKeySerialNumber(PWDFDEVICE_INIT  DeviceInit, PLONG SerialNumber)
{
    NTSTATUS				status = STATUS_SUCCESS;
    WCHAR					HwKeyName[260];
    PWSTR					leaf;
    ULONG					out;
    UNICODE_STRING			usLeaf;

    // Get the name of the HW key
    status = GetHwKeyName(DeviceInit, HwKeyName);
    if (!NT_SUCCESS(status))
        return status;

    // Extract the name of the leaf key:
    // Example: 
    //	If the HW key is HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\Root\HIDCLASS\0000
    //	then extract "0000"
    // Get the HW Key by going back one back-slash
    leaf = wcsrchr(HwKeyName, L'\\');
    if (!leaf)
        return STATUS_UNSUCCESSFUL;

    // Convert to number
    RtlInitUnicodeString(&usLeaf, &(leaf[1]));
    RtlUnicodeStringToInteger(&usLeaf, 10, &out);
    *SerialNumber = out;

    return status;

}

VOID FfbDisableAll(PDEVICE_EXTENSION devContext)
{
    size_t szarry, szelement, sz;
    size_t i;
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_FFB, "FfbDisableAll: entering\n");

    // Initialize all joysticks so they are not FFB capable.
    if (!devContext)
        return;

    szarry = sizeof(devContext->FfbEnable);
    szelement = sizeof(devContext->FfbEnable[0]);
    sz = szarry/szelement;

    for (i = 0; i<sz; i++)
        devContext->FfbEnable[i] = FALSE;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_FFB, "FfbDisableAll: exiting\n");
    return;
}

#pragma warning(disable: 4995)
VOID LogEvent(NTSTATUS code, PWSTR msg, PVOID pObj)
{

    PIO_ERROR_LOG_PACKET p;
    USHORT DumpDataSize = 0;
    ULONG packetlen = sizeof(IO_ERROR_LOG_PACKET) + DumpDataSize;

    // An error log entry needs a device object or a driver object
    if (!pObj)
        return;

    if (msg)
        packetlen += (ULONG)((wcslen(msg) + 1) * sizeof(WCHAR));

    if (packetlen > ERROR_LOG_MAXIMUM_SIZE)
        return;
    // Allocate error log entry (will be free when sending)
    p = (PIO_ERROR_LOG_PACKET)IoAllocateErrorLogEntry(pObj, (UCHAR)packetlen);
    if (!p)
        return;

    memset(p, 0, sizeof(IO_ERROR_LOG_PACKET));
    p->ErrorCode = code;
    p->FinalStatus = 0;

    p->DumpDataSize = DumpDataSize;
    //p->DumpData[0] = <whatever>;

    p->StringOffset = sizeof(IO_ERROR_LOG_PACKET) + p->DumpDataSize;

    if (msg) {
        p->NumberOfStrings = 1;
        // wcscpy((PWSTR)((PUCHAR)p + p->StringOffset), msg);
        wcscpy_s((PWSTR)((PUCHAR)p + p->StringOffset), (ULONG)((wcslen(msg) + 1)), msg); // TODO: Fix this line and remove the line above
    } else
        p->NumberOfStrings = 0;

    // Send error log to system's log and release error log entry
    IoWriteErrorLogEntry(p);
}

VOID LogEventWithStatus(NTSTATUS code, PWSTR msg, PVOID pObj, NTSTATUS stat)
{

    WCHAR  strStat[12];
    PIO_ERROR_LOG_PACKET p;
    USHORT DumpDataSize = 0;
    ULONG packetlen;

    // An error log entry needs a device object or a driver object
    if (!pObj)
        return;

    strStat[0] = L'\0';
    RtlStringCchPrintfW((NTSTRSAFE_PWSTR)strStat, 12, L"0x%08x", stat);

    packetlen = (ULONG)(sizeof(IO_ERROR_LOG_PACKET) + DumpDataSize + (wcslen(strStat) + 1) * sizeof(WCHAR));
    if (msg)
        packetlen += (ULONG)((wcslen(msg) + 1) * sizeof(WCHAR));

    if (packetlen > ERROR_LOG_MAXIMUM_SIZE)
        return;
    p = (PIO_ERROR_LOG_PACKET)IoAllocateErrorLogEntry(pObj, (UCHAR)packetlen);
    if (!p)
        return;

    memset(p, 0, sizeof(IO_ERROR_LOG_PACKET));
    p->ErrorCode = code;
    p->FinalStatus = stat;


    p->DumpDataSize = DumpDataSize;
    //p->DumpData[0] = <whatever>;

    p->StringOffset = sizeof(IO_ERROR_LOG_PACKET) + p->DumpDataSize;

    if (msg) {
        p->NumberOfStrings = 2;
        //wcscpy((PWSTR)((PUCHAR)p + p->StringOffset), msg);
        wcscpy_s((PWSTR)((PUCHAR)p + p->StringOffset), (ULONG)(wcslen(msg) + 1), msg);	 // TODO: Fix this line and remove the line above

        //wcscpy((PWSTR)((PUCHAR)p + p->StringOffset + (wcslen(msg) + 1) * sizeof(WCHAR)), strStat);
        wcscpy_s((PWSTR)((PUCHAR)p + p->StringOffset + (wcslen(msg) + 1) * sizeof(WCHAR)), wcslen(strStat) + 1, strStat); // TODO: Fix this line and remove the line above
    } else {
        p->NumberOfStrings = 1;
        //wcscpy((PWSTR)((PUCHAR)p + p->StringOffset), strStat);
        wcscpy_s((PWSTR)((PUCHAR)p + p->StringOffset), wcslen(strStat) + 1, strStat);		// TODO: Fix this line and remove the line above
    };

    IoWriteErrorLogEntry(p);
}

#pragma warning(default: 4995)


#if !defined(EVENT_TRACING)
VOID
TraceEvents(
    IN ULONG   TraceEventsLevel,
    IN ULONG   TraceEventsFlag,
    IN PCCHAR  DebugMessage,
    ...
)

/*++

Routine Description:

Debug print for the sample driver.

Arguments:

TraceEventsLevel - print level between 0 and 3, with 3 the most verbose

Return Value:

None.

--*/
{
#if DBG
#define     TEMP_BUFFER_SIZE        512
    va_list    list;
    CHAR       debugMessageBuffer[TEMP_BUFFER_SIZE];
    NTSTATUS   status;

    va_start(list, DebugMessage);

    if (DebugMessage) {

        //
        // Using new safe string functions instead of _vsnprintf.
        // This function takes care of NULL terminating if the message
        // is longer than the buffer.
        //
        status = RtlStringCbVPrintfA(debugMessageBuffer,
                                     sizeof(debugMessageBuffer),
                                     DebugMessage,
                                     list);
        if (!NT_SUCCESS(status)) {

            DbgPrint(_DRIVER_NAME_": RtlStringCbVPrintfA failed 0x%x\n", status);
            return;
        }
        if (TraceEventsLevel <= TRACE_LEVEL_ERROR ||
            (TraceEventsLevel <= DebugLevel &&
             ((TraceEventsFlag & DebugFlag) == TraceEventsFlag))) {
            DbgPrint("%s%s", _DRIVER_NAME_, debugMessageBuffer);
        }
    }
    va_end(list);

    return;
#else
    UNREFERENCED_PARAMETER(TraceEventsLevel);
    UNREFERENCED_PARAMETER(TraceEventsFlag);
    UNREFERENCED_PARAMETER(DebugMessage);
#endif
}

#endif

