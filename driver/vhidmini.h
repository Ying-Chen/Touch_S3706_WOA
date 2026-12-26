/*++

Copyright (C) Microsoft Corporation, All Rights Reserved.

Module Name:

    vhidmini.h

Abstract:

    Type definitions for the Synaptics S3706 touchscreen HID minidriver.

Environment:

    Kernel-Mode Driver Framework (KMDF)

--*/

#include <ntddk.h>
#include <wdm.h>
#include <ntstrsafe.h>

#include <wdf.h>

#include <hidport.h>  // located in $(DDK_INC_PATH)/wdm

#include <spb.h>
#include <gpio.h>

#include "common.h"

#define RESHUB_USE_HELPER_ROUTINES
#include "reshub.h"

/* S3706 geometry (DT: touchpanel,panel-coords) */
#define SYNA3706_MAX_X  1080
#define SYNA3706_MAX_Y  2340

typedef UCHAR HID_REPORT_DESCRIPTOR, *PHID_REPORT_DESCRIPTOR;

DRIVER_INITIALIZE                   DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD           EvtDeviceAdd;

EVT_WDF_DEVICE_PREPARE_HARDWARE      OnPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE      OnReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY              OnD0Entry;
EVT_WDF_DEVICE_D0_EXIT               OnD0Exit;

typedef struct
{
    BYTE reportId;                                 // Report ID = 0x54 'T'
    BYTE DIG_TouchScreenContactCountMaximum;       // Contact Count Maximum
} featureReport54_t;

typedef struct __declspec(align(2))
{
    BYTE reportId;                                 // Report ID = 0x54 'T'
    BYTE points[60];                               // 10 fingers x 6 bytes
    BYTE DIG_TouchScreenContactCount;              // Contact Count
} inputReport54_t;

typedef struct _DEVICE_CONTEXT
{
    WDFDEVICE               Device;
    WDFQUEUE                DefaultQueue;
    WDFQUEUE                ManualQueue;
    HID_DEVICE_ATTRIBUTES   HidDeviceAttributes;
    HID_DESCRIPTOR          HidDescriptor;
    PHID_REPORT_DESCRIPTOR  ReportDescriptor;
    inputReport54_t         InputReport;
    WDFSPINLOCK             InputReportLock;
    BOOLEAN                 InputReportPending;

    LARGE_INTEGER           PeripheralId;
    WDFINTERRUPT            Interrupt;
    WDFIOTARGET             SpbController;
    BOOLEAN                 SpbOpened;
    BOOLEAN                 TouchIrqEnabled;
    LARGE_INTEGER           ResetGpioId;
    BOOLEAN                 HasResetGpio;
    WDFIOTARGET             ResetGpio;

} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetDeviceContext);

typedef struct _QUEUE_CONTEXT
{
    WDFQUEUE                Queue;
    PDEVICE_CONTEXT         DeviceContext;

} QUEUE_CONTEXT, *PQUEUE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(QUEUE_CONTEXT, GetQueueContext);

NTSTATUS
QueueCreate(
    _In_  WDFDEVICE         Device,
    _Out_ WDFQUEUE          *Queue
    );

typedef struct _MANUAL_QUEUE_CONTEXT
{
    WDFQUEUE                Queue;
    PDEVICE_CONTEXT         DeviceContext;

} MANUAL_QUEUE_CONTEXT, *PMANUAL_QUEUE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MANUAL_QUEUE_CONTEXT, GetManualQueueContext);

NTSTATUS
ManualQueueCreate(
    _In_  WDFDEVICE         Device,
    _Out_ WDFQUEUE          *Queue
    );

NTSTATUS
ReadReport(
    _In_  PQUEUE_CONTEXT    QueueContext,
    _In_  WDFREQUEST        Request,
    _Always_(_Out_)
          BOOLEAN*          CompleteRequest
    );

NTSTATUS
GetFeature(
    _In_  PQUEUE_CONTEXT    QueueContext,
    _In_  WDFREQUEST        Request
    );

NTSTATUS
SetFeature(
    _In_  PQUEUE_CONTEXT    QueueContext,
    _In_  WDFREQUEST        Request
    );

NTSTATUS
GetInputReport(
    _In_  PQUEUE_CONTEXT    QueueContext,
    _In_  WDFREQUEST        Request
    );

NTSTATUS
GetString(
    _In_  WDFREQUEST        Request
    );

NTSTATUS
GetIndexedString(
    _In_  WDFREQUEST        Request
    );

NTSTATUS
GetStringId(
    _In_  WDFREQUEST        Request,
    _Out_ ULONG            *StringId,
    _Out_ ULONG            *LanguageId
    );

NTSTATUS
RequestCopyFromBuffer(
    _In_  WDFREQUEST        Request,
    _In_  PVOID             SourceBuffer,
    _When_(NumBytesToCopyFrom == 0, __drv_reportError(NumBytesToCopyFrom cannot be zero))
    _In_  size_t            NumBytesToCopyFrom
    );

NTSTATUS
RequestGetHidXferPacket_ToReadFromDevice(
    _In_  WDFREQUEST        Request,
    _Out_ HID_XFER_PACKET  *Packet
    );

NTSTATUS
RequestGetHidXferPacket_ToWriteToDevice(
    _In_  WDFREQUEST        Request,
    _Out_ HID_XFER_PACKET  *Packet
    );

BOOLEAN
OnInterruptIsr(
    _In_  WDFINTERRUPT FxInterrupt,
    _In_  ULONG        MessageID
    );

NTSTATUS
SpbDeviceOpen(
    _In_  PDEVICE_CONTEXT  pDevice
    );

VOID
SpbDeviceClose(
    _In_  PDEVICE_CONTEXT  pDevice
    );

NTSTATUS
SpbDeviceWrite(
    _In_ PDEVICE_CONTEXT pDevice,
    _In_ PVOID pInputBuffer,
    _In_ size_t inputBufferLength
    );

NTSTATUS
SpbWriteRead(
    _In_                            PDEVICE_CONTEXT pDevice,
    _In_reads_(SendLength)          PVOID           SendData,
    _In_                            USHORT          SendLength,
    _Out_writes_(Length)            PVOID           Data,
    _In_                            USHORT          Length,
    _In_                            ULONG           DelayUs
    );

NTSTATUS
OpenResetGpio(
    _In_ PDEVICE_CONTEXT pDevice
    );

NTSTATUS
SetResetGpio(
    _In_ PDEVICE_CONTEXT pDevice
    );

//
// Report ID 0x54 is used for both the touch input report and the
// "Contact Count Maximum" feature report described by the report descriptor.
//
#define TOUCH_REPORT_ID         0x54

//
// HID device attributes returned in response to IOCTL_HID_GET_DEVICE_ATTRIBUTES.
//
#define SYNA3706_PID            0x3706
#define SYNA3706_VID            0x06CB
#define SYNA3706_VERSION        0x0100
