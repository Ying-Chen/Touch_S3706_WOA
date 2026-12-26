/*++

Copyright (C) Microsoft Corporation, All Rights Reserved.

Module Name:

    vhidmini.c

Abstract:

    Synaptics S3706 touchscreen HID minidriver (I2C / RMI4).

Environment:

    Windows Driver Framework (WDF)

--*/

#include "vhidmini.h"

//
// Diagnostic switch: 1 = leave the controller's F01 INT output and the
// WDF/GPIO interrupt disabled. Combine with the skips below for the
// no-I2C/no-reset bisection. Set to 0 for normal operation (or override
// with /DTOUCH_DIAG_NO_IRQ=0).
//
#ifndef TOUCH_DIAG_NO_IRQ
#define TOUCH_DIAG_NO_IRQ 0
#endif

//
// Further diagnostic skips (only meaningful for diagnostic builds):
//   TOUCH_DIAG_SKIP_I2C   1 = open the I2C target but do no RMI4 transaction.
//   TOUCH_DIAG_SKIP_RESET 1 = do not toggle the reset GPIO.
//   TOUCH_DIAG_SKIP_SPB_OPEN 1 = do not open the I2C target at all.
//
#ifndef TOUCH_DIAG_SKIP_I2C
#define TOUCH_DIAG_SKIP_I2C 0
#endif
#ifndef TOUCH_DIAG_SKIP_RESET
#define TOUCH_DIAG_SKIP_RESET 0
#endif
#ifndef TOUCH_DIAG_SKIP_SPB_OPEN
#define TOUCH_DIAG_SKIP_SPB_OPEN 0
#endif

//
// Diagnostic: how far the RMI4 init goes when TOUCH_DIAG_SKIP_I2C is 0.
//   1 = page-select write only
//   2 = page select + F12/F01 PDT reads
//   3 = full init
//
#ifndef TOUCH_DIAG_I2C_STAGE
#define TOUCH_DIAG_I2C_STAGE 3
#endif

//
// Volatile so the compiler cannot fold the diagnostic stage and mark the
// remaining init code as unreachable (C4702 is treated as an error here).
//
volatile ULONG g_TouchDiagI2cStage = TOUCH_DIAG_I2C_STAGE;

#if (TOUCH_DIAG_NO_IRQ || TOUCH_DIAG_SKIP_I2C || TOUCH_DIAG_SKIP_RESET || TOUCH_DIAG_SKIP_SPB_OPEN) && (TOUCH_DIAG_I2C_STAGE <= 2)
//
// The diagnostic stage early-return intentionally leaves the rest of the
// init code unreachable for the optimizer. Do not fail the diagnostic build
// on that (the normal build does not enable this pragma).
//
#pragma warning(disable: 4702)
#endif

/* RMI4 register bases for Synaptics S3706 (parsed at init) */
BYTE g_F12_DataBase = 0;
BYTE g_F01_DataBase = 0;
BYTE g_F01_Ctrl00   = 0;
BYTE g_F01_Ctrl01   = 0;

//
// F01 interrupt enable/status bit for the F12 2D touch (absolute) source.
// The other bits (relative data, buttons, health) are not handled by this
// driver and must stay disabled: an enabled-but-unserviced source can hold
// the level-triggered GpioInt asserted forever.
//
#define RMI_F01_IRQ_TOUCH   0x04

//
// Report descriptor for the Windows touchscreen (10 fingers) plus the
// "Contact Count Maximum" feature report. Returned for
// IOCTL_HID_GET_REPORT_DESCRIPTOR.
//
HID_REPORT_DESCRIPTOR       G_DefaultReportDescriptor[] = {
    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x04,     //   (LOCAL)USAGE              0x000D0004 Touch Screen(Application Collection)
    0xA1, 0x01,     //   (MAIN)COLLECTION         0x01 Application(Usage = 0x000D0004: Page = Digitizer Device Page, Usage = Touch Screen, Type = Application Collection)
    0x85, 0x54,     //     (GLOBAL)REPORT_ID          0x54 (84) 'T'

    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x14,           //    (GLOBAL)LOGICAL_MINIMUM(0)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //46 47
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //55 56
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical
    
    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //99 100
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //108 109
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical

    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //99 100
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //108 109
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical

    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //99 100
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //108 109
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical

    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //99 100
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //108 109
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical
    
    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //99 100
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //108 109
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical

    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //99 100
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //108 109
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical

    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //99 100
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //108 109
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical

    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //99 100
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //108 109
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical

    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x22,     //     (LOCAL)USAGE              0x000D0022 Finger(Logical Collection)
    0xA1, 0x02,     //     (MAIN)COLLECTION         0x02 Logical(Usage = 0x000D0022: Page = Digitizer Device Page, Usage = Finger, Type = Logical Collection)
    0x09, 0x42,     //       (LOCAL)USAGE              0x000D0042 Tip Switch(Momentary Control)
    0x25, 0x01,     //       (GLOBAL)LOGICAL_MAXIMUM    0x01 (1)
    0x75, 0x01,     //       (GLOBAL)REPORT_SIZE        0x01 (1) Number of bits per field
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x32,     //       (LOCAL)USAGE              0x000D0032 In Range(Momentary Control)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x47,     //       (LOCAL)USAGE              0x000D0047 Confidence(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 1 bit) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x95, 0x05,     //       (GLOBAL)REPORT_COUNT       0x05 (5) Number of fields
    0x81, 0x03,     //       (MAIN)INPUT              0x00000003 (5 fields x 1 bit) 1 = Constant 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x75, 0x08,     //       (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x95, 0x01,     //       (GLOBAL)REPORT_COUNT       0x01 (1) Number of fields
    0x09, 0x51,     //       (LOCAL)USAGE              0x000D0051 Contact Identifier(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x05, 0x01,     //       (GLOBAL)USAGE_PAGE         0x0001 Generic Desktop Page
    0x26, 0x38, 0x04,   // (GLOBAL) LOGICAL_MAXIMUM    0x0438 (1080)    //99 100
    0x75, 0x10,     //       (GLOBAL)REPORT_SIZE        0x10 (16) Number of bits per field
    0x09, 0x30,     //       (LOCAL)USAGE              0x00010030 X(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x26, 0x24, 0x09,   // (GLOBAL) LOGICAL_MAXIMUM    0x0924 (2340)    //108 109
    0x09, 0x31,     //       (LOCAL)USAGE              0x00010031 Y(Dynamic Value)
    0x81, 0x02,     //       (MAIN)INPUT              0x00000002 (1 field x 16 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Logical

    0x05, 0x0D,     // (GLOBAL) USAGE_PAGE         0x000D Digitizer Device Page
    0x09, 0x54,     //     (LOCAL)USAGE              0x000D0054 Contact Count(Dynamic Value)
    0x75, 0x08,     //     (GLOBAL)REPORT_SIZE        0x08 (8) Number of bits per field
    0x25, 0x0A,     //     (GLOBAL)LOGICAL_MAXIMUM    0x0A (10)
    0x81, 0x02,     //     (MAIN)INPUT              0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0x09, 0x55,     //     (LOCAL)USAGE              0x000D0055 Contact Count Maximum(Static Value)
    0xB1, 0x02,     //     (MAIN)FEATURE            0x00000002 (1 field x 8 bits) 0 = Data 1 = Variable 0 = Absolute 0 = NoWrap 0 = Linear 0 = PrefState 0 = NoNull 0 = NonVolatile 0 = Bitmap
    0xC0,           // (MAIN)   END_COLLECTION     Application

};

featureReport54_t features = {TOUCH_REPORT_ID, 10};
//
// This is the default HID descriptor returned by the mini driver
// in response to IOCTL_HID_GET_DEVICE_DESCRIPTOR. The size
// of report descriptor is currently the size of G_DefaultReportDescriptor.
//

HID_DESCRIPTOR              G_DefaultHidDescriptor = {
    0x09,   // length of HID descriptor
    0x21,   // descriptor type == HID  0x21
    0x0100, // hid spec release
    0x00,   // country code == Not Specified
    0x01,   // number of HID class descriptors
    {                                       //DescriptorList[0]
        0x22,                               //report descriptor type 0x22
        sizeof(G_DefaultReportDescriptor)   //total length of report descriptor
    }
};

NTSTATUS
DriverEntry(
    _In_  PDRIVER_OBJECT    DriverObject,
    _In_  PUNICODE_STRING   RegistryPath
    )
/*++

Routine Description:
    DriverEntry initializes the driver and is the first routine called by the
    system after the driver is loaded. DriverEntry specifies the other entry
    points in the function driver, such as EvtDevice and DriverUnload.

Parameters Description:

    DriverObject - represents the instance of the function driver that is loaded
    into memory. DriverEntry must initialize members of DriverObject before it
    returns to the caller. DriverObject is allocated by the system before the
    driver is loaded, and it is released by the system after the system unloads
    the function driver from memory.

    RegistryPath - represents the driver specific path in the Registry.
    The function driver can use the path to store driver related data between
    reboots. The path does not store hardware instance specific data.

Return Value:

    STATUS_SUCCESS, or another status value for which NT_SUCCESS(status) equals
                    TRUE if successful,

    STATUS_UNSUCCESSFUL, or another status for which NT_SUCCESS(status) equals
                    FALSE otherwise.

--*/
{
    WDF_DRIVER_CONFIG       config;
    NTSTATUS                status;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    WDF_DRIVER_CONFIG_INIT(&config, EvtDeviceAdd);

    status = WdfDriverCreate(DriverObject,
                            RegistryPath,
                            WDF_NO_OBJECT_ATTRIBUTES,
                            &config,
                            WDF_NO_HANDLE);
    return status;
}
NTSTATUS
EvtDeviceAdd(
    _In_  WDFDRIVER         Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
    )
/*++
Routine Description:

    EvtDeviceAdd is called by the framework in response to AddDevice
    call from the PnP manager. We create and initialize a device object to
    represent a new instance of the device.

Arguments:

    Driver - Handle to a framework driver object created in DriverEntry

    DeviceInit - Pointer to a framework-allocated WDFDEVICE_INIT structure.

Return Value:

    NTSTATUS

--*/
{
    NTSTATUS                status;
    WDF_OBJECT_ATTRIBUTES   deviceAttributes;
    WDF_OBJECT_ATTRIBUTES   spinlockAttributes;
    WDFDEVICE               device;
    PDEVICE_CONTEXT         deviceContext;
    PHID_DEVICE_ATTRIBUTES  hidAttributes;
    UNREFERENCED_PARAMETER  (Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);

    pnpCallbacks.EvtDevicePrepareHardware = OnPrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = OnReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry = OnD0Entry;
    pnpCallbacks.EvtDeviceD0Exit = OnD0Exit;


    //
    // Mark ourselves as a filter, which also relinquishes power policy ownership
    //
    WdfFdoInitSetFilter(DeviceInit);

    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
                            &deviceAttributes,
                            DEVICE_CONTEXT);

    status = WdfDeviceCreate(&DeviceInit,
                            &deviceAttributes,
                            &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    deviceContext = GetDeviceContext(device);
    deviceContext->Device       = device;

    RtlZeroMemory(&deviceContext->InputReport, sizeof(deviceContext->InputReport));
    deviceContext->InputReport.reportId = TOUCH_REPORT_ID;
    deviceContext->InputReportPending = FALSE;

    WDF_OBJECT_ATTRIBUTES_INIT(&spinlockAttributes);
    spinlockAttributes.ParentObject = device;
    status = WdfSpinLockCreate(&spinlockAttributes,
                               &deviceContext->InputReportLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    hidAttributes = &deviceContext->HidDeviceAttributes;
    RtlZeroMemory(hidAttributes, sizeof(HID_DEVICE_ATTRIBUTES));
    hidAttributes->Size         = sizeof(HID_DEVICE_ATTRIBUTES);
    hidAttributes->VendorID     = SYNA3706_VID;
    hidAttributes->ProductID    = SYNA3706_PID;
    hidAttributes->VersionNumber = SYNA3706_VERSION;

    status = QueueCreate(device,
                         &deviceContext->DefaultQueue);
    if( !NT_SUCCESS(status) ) {
        return status;
    }

    status = ManualQueueCreate(device,
                               &deviceContext->ManualQueue);
    if( !NT_SUCCESS(status) ) {
        return status;
    }

    //
    // Use the built-in report descriptor/HID descriptor. Set them here so
    // GET_REPORT_DESCRIPTOR works before D0Entry starts the I2C/RMI4 init.
    //
    deviceContext->ReportDescriptor = G_DefaultReportDescriptor;
    deviceContext->HidDescriptor = G_DefaultHidDescriptor;

    status = STATUS_SUCCESS;

    return status;
}

NTSTATUS
OnPrepareHardware(
        _In_  WDFDEVICE     FxDevice,
        _In_  WDFCMRESLIST  FxResourcesRaw,
        _In_  WDFCMRESLIST  FxResourcesTranslated
    )
    /*++

        Routine Description:

        This routine caches the SPB resource connection ID.

        Arguments:

        FxDevice - a handle to the framework device object
        FxResourcesRaw - list of translated hardware resources that
            the PnP manager has assigned to the device
        FxResourcesTranslated - list of raw hardware resources that
            the PnP manager has assigned to the device

        Return Value:

        Status

    --*/
{
    PDEVICE_CONTEXT pDevice = GetDeviceContext(FxDevice);
    BOOLEAN fSpbResourceFound = FALSE;
    BOOLEAN fInterruptResourceFound = FALSE;
    ULONG interruptIndex = 0;
    NTSTATUS status = STATUS_SUCCESS;

    //
    // Parse the peripheral's resources.
    //

    ULONG resourceCount = WdfCmResourceListGetCount(FxResourcesTranslated);

    for (ULONG i = 0; i < resourceCount; i++)
    {

        PCM_PARTIAL_RESOURCE_DESCRIPTOR pDescriptor;
        UCHAR Class;
        UCHAR Type;

        pDescriptor = WdfCmResourceListGetDescriptor(
            FxResourcesTranslated, i);

        switch (pDescriptor->Type)
        {
        case CmResourceTypeConnection:
            Class = pDescriptor->u.Connection.Class;
            Type = pDescriptor->u.Connection.Type;

            //
            // The S3706 touch controller is on I2C8 at address 0x20.
            //
            if ((Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL) &&
                (Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C))
            {
                if (fSpbResourceFound == FALSE)
                {
                    pDevice->PeripheralId.LowPart =
                        pDescriptor->u.Connection.IdLowPart;
                    pDevice->PeripheralId.HighPart =
                        pDescriptor->u.Connection.IdHighPart;

                    fSpbResourceFound = TRUE;
                }
            }
            else if ((Class == CM_RESOURCE_CONNECTION_CLASS_GPIO) &&
                     (Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO))
            {
                pDevice->ResetGpioId.LowPart =
                    pDescriptor->u.Connection.IdLowPart;
                pDevice->ResetGpioId.HighPart =
                    pDescriptor->u.Connection.IdHighPart;
                pDevice->HasResetGpio = TRUE;
            }
            break;
        case CmResourceTypeInterrupt:
            if (fInterruptResourceFound == FALSE)
            {
                fInterruptResourceFound = TRUE;
                interruptIndex = i;
            }
            break;
        default:
            break;
        }
    }

    //
    // An SPB resource is required.
    //

    if (fSpbResourceFound == FALSE)
    {
        status = STATUS_NOT_FOUND;
    }

    //
    // Create the interrupt if an interrupt
    // resource was found.
    //

    if (NT_SUCCESS(status))
    {
        if (fInterruptResourceFound == TRUE)
        {
            WDF_INTERRUPT_CONFIG interruptConfig;
            WDF_INTERRUPT_CONFIG_INIT(
                &interruptConfig,
                OnInterruptIsr,
                NULL);

            interruptConfig.PassiveHandling = TRUE;
            interruptConfig.InterruptTranslated = WdfCmResourceListGetDescriptor(
                FxResourcesTranslated,
                interruptIndex);
            interruptConfig.InterruptRaw = WdfCmResourceListGetDescriptor(
                FxResourcesRaw,
                interruptIndex);

            status = WdfInterruptCreate(
                pDevice->Device,
                &interruptConfig,
                WDF_NO_OBJECT_ATTRIBUTES,
                &pDevice->Interrupt);

            if (NT_SUCCESS(status))
            {
                WdfInterruptDisable(pDevice->Interrupt);
            }
        }
    }

    if (NT_SUCCESS(status) && pDevice->HasResetGpio)
    {
        status = OpenResetGpio(pDevice);
    }

    return status;
}

NTSTATUS
    OnReleaseHardware(
        _In_  WDFDEVICE     FxDevice,
        _In_  WDFCMRESLIST  FxResourcesTranslated
    )
    /*++

        Routine Description:

        Arguments:

        FxDevice - a handle to the framework device object
        FxResourcesTranslated - list of raw hardware resources that
            the PnP manager has assigned to the device

        Return Value:

        Status

    --*/
{
    PDEVICE_CONTEXT pDevice = GetDeviceContext(FxDevice);
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(FxResourcesTranslated);

    if (pDevice->Interrupt != NULL)
    {
        WdfObjectDelete(pDevice->Interrupt);
    }

    if (pDevice->ResetGpio != NULL)
    {
        WdfObjectDelete(pDevice->ResetGpio);
        pDevice->ResetGpio = NULL;
    }

    return status;
}

NTSTATUS
OnD0Entry(
    _In_  WDFDEVICE               FxDevice,
    _In_  WDF_POWER_DEVICE_STATE  FxPreviousState
)
/*++

    Routine Description:

    This routine allocates objects needed by the driver.

    Arguments:

    FxDevice - a handle to the framework device object
    FxPreviousState - previous power state

    Return Value:

    Status

--*/
{
    UNREFERENCED_PARAMETER(FxPreviousState);

    PDEVICE_CONTEXT pDevice = GetDeviceContext(FxDevice);
    NTSTATUS status;

    //
    // Create the SPB target.
    //

    WDF_OBJECT_ATTRIBUTES targetAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&targetAttributes);

    status = WdfIoTargetCreate(
        pDevice->Device,
        &targetAttributes,
        &pDevice->SpbController);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    //
    // Do not hand a pre-suspend report to a new read request after resume.
    //
    WdfSpinLockAcquire(pDevice->InputReportLock);
    RtlZeroMemory(&pDevice->InputReport, sizeof(pDevice->InputReport));
    pDevice->InputReport.reportId = TOUCH_REPORT_ID;
    pDevice->InputReportPending = FALSE;
    WdfSpinLockRelease(pDevice->InputReportLock);

    status = SpbDeviceOpen(pDevice);

    return status;
}

NTSTATUS
OnD0Exit(
    _In_  WDFDEVICE               FxDevice,
    _In_  WDF_POWER_DEVICE_STATE  FxPreviousState
)
/*++

    Routine Description:

    This routine destroys objects needed by the driver.

    Arguments:

    FxDevice - a handle to the framework device object
    FxPreviousState - previous power state

    Return Value:

    Status

--*/
{
    UNREFERENCED_PARAMETER(FxPreviousState);

    PDEVICE_CONTEXT pDevice = GetDeviceContext(FxDevice);

    SpbDeviceClose(pDevice);

    WdfSpinLockAcquire(pDevice->InputReportLock);
    RtlZeroMemory(&pDevice->InputReport, sizeof(pDevice->InputReport));
    pDevice->InputReport.reportId = TOUCH_REPORT_ID;
    pDevice->InputReportPending = FALSE;
    WdfSpinLockRelease(pDevice->InputReportLock);

    if (pDevice->SpbController != WDF_NO_HANDLE)
    {
        WdfObjectDelete(pDevice->SpbController);
        pDevice->SpbController = WDF_NO_HANDLE;
    }

    return STATUS_SUCCESS;
}


EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL EvtIoDeviceControl;

NTSTATUS
QueueCreate(
    _In_  WDFDEVICE         Device,
    _Out_ WDFQUEUE          *Queue
    )
/*++
Routine Description:

    This function creates a default, parallel I/O queue to proces IOCTLs
    from hidclass.sys.

Arguments:

    Device - Handle to a framework device object.

    Queue - Output pointer to a framework I/O queue handle, on success.

Return Value:

    NTSTATUS

--*/
{
    NTSTATUS                status;
    WDF_IO_QUEUE_CONFIG     queueConfig;
    WDF_OBJECT_ATTRIBUTES   queueAttributes;
    WDFQUEUE                queue;
    PQUEUE_CONTEXT          queueContext;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(
                            &queueConfig,
                            WdfIoQueueDispatchParallel);

    queueConfig.EvtIoInternalDeviceControl  = EvtIoDeviceControl;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
                            &queueAttributes,
                            QUEUE_CONTEXT);

    status = WdfIoQueueCreate(
                            Device,
                            &queueConfig,
                            &queueAttributes,
                            &queue);

    if( !NT_SUCCESS(status) ) {
        return status;
    }

    queueContext = GetQueueContext(queue);
    queueContext->Queue         = queue;
    queueContext->DeviceContext = GetDeviceContext(Device);

    *Queue = queue;
    
    return status;
}

VOID
EvtIoDeviceControl(
    _In_  WDFQUEUE          Queue,
    _In_  WDFREQUEST        Request,
    _In_  size_t            OutputBufferLength,
    _In_  size_t            InputBufferLength,
    _In_  ULONG             IoControlCode
    )
/*++
Routine Description:

    This event callback function is called when the driver receives an

    KMDF IOCTL_HID_Xxx code while handling IRP_MJ_INTERNAL_DEVICE_CONTROL

Arguments:

    Queue - A handle to the queue object that is associated with the I/O request

    Request - A handle to a framework request object.

    OutputBufferLength - The length, in bytes, of the request's output buffer,
            if an output buffer is available.

    InputBufferLength - The length, in bytes, of the request's input buffer, if
            an input buffer is available.

    IoControlCode - The driver or system defined IOCTL associated with the request

Return Value:

    NTSTATUS

--*/
{
    NTSTATUS                status;
    BOOLEAN                 completeRequest = TRUE;
    WDFDEVICE               device = WdfIoQueueGetDevice(Queue);
    PDEVICE_CONTEXT         deviceContext = NULL;
    PQUEUE_CONTEXT          queueContext = GetQueueContext(Queue);
    UNREFERENCED_PARAMETER  (OutputBufferLength);
    UNREFERENCED_PARAMETER  (InputBufferLength);

    deviceContext = GetDeviceContext(device);

    switch (IoControlCode)
    {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:   // METHOD_NEITHER
        //
        // Retrieves the device's HID descriptor.
        //
        _Analysis_assume_(deviceContext->HidDescriptor.bLength != 0);
        status = RequestCopyFromBuffer(Request,
                            &deviceContext->HidDescriptor,
                            deviceContext->HidDescriptor.bLength);
        break;

    case IOCTL_HID_GET_DEVICE_ATTRIBUTES:   // METHOD_NEITHER
        //
        //Retrieves a device's attributes in a HID_DEVICE_ATTRIBUTES structure.
        //
        status = RequestCopyFromBuffer(Request,
                            &queueContext->DeviceContext->HidDeviceAttributes,
                            sizeof(HID_DEVICE_ATTRIBUTES));
        break;

    case IOCTL_HID_GET_REPORT_DESCRIPTOR:   // METHOD_NEITHER
        //
        //Obtains the report descriptor for the HID device.
        //
        status = RequestCopyFromBuffer(Request,
                            deviceContext->ReportDescriptor,
                            deviceContext->HidDescriptor.DescriptorList[0].wReportLength);
        break;

    case IOCTL_HID_READ_REPORT:             // METHOD_NEITHER
        //
        // Returns a report from the device into a class driver-supplied
        // buffer.
        //
        status = ReadReport(queueContext, Request, &completeRequest);
        break;

    case IOCTL_HID_GET_FEATURE:             // METHOD_OUT_DIRECT

        status = GetFeature(queueContext, Request);
        break;

    case IOCTL_HID_SET_FEATURE:             // METHOD_IN_DIRECT

        status = SetFeature(queueContext, Request);
        break;

    case IOCTL_HID_GET_INPUT_REPORT:        // METHOD_OUT_DIRECT

        status = GetInputReport(queueContext, Request);
        break;

    case IOCTL_HID_GET_STRING:                      // METHOD_NEITHER

        status = GetString(Request);
        break;

    case IOCTL_HID_GET_INDEXED_STRING:              // METHOD_OUT_DIRECT

        status = GetIndexedString(Request);
        break;

    case IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST:  // METHOD_NEITHER
        //
        // This has the USBSS Idle notification callback. If the lower driver
        // can handle it (e.g. USB stack can handle it) then pass it down
        // otherwise complete it here as not inplemented. For a virtual
        // device, idling is not needed.
        //
        // Not implemented. fall through...
        //
    case IOCTL_HID_ACTIVATE_DEVICE:                 // METHOD_NEITHER
    case IOCTL_HID_DEACTIVATE_DEVICE:               // METHOD_NEITHER
    case IOCTL_GET_PHYSICAL_DESCRIPTOR:             // METHOD_OUT_DIRECT
        //
        // We don't do anything for these IOCTLs but some minidrivers might.
        //
        // Not implemented. fall through...
        //
    default:
        status = STATUS_NOT_IMPLEMENTED;
        break;
    }

    //
    // Complete the request. Information value has already been set by request
    // handlers.
    //
    if (completeRequest) {
        WdfRequestComplete(Request, status);
    }
}

NTSTATUS
RequestCopyFromBuffer(
    _In_  WDFREQUEST        Request,
    _In_  PVOID             SourceBuffer,
    _When_(NumBytesToCopyFrom == 0, __drv_reportError(NumBytesToCopyFrom cannot be zero))
    _In_  size_t            NumBytesToCopyFrom
    )
/*++

Routine Description:

    A helper function to copy specified bytes to the request's output memory

Arguments:

    Request - A handle to a framework request object.

    SourceBuffer - The buffer to copy data from.

    NumBytesToCopyFrom - The length, in bytes, of data to be copied.

Return Value:

    NTSTATUS

--*/
{
    NTSTATUS                status;
    WDFMEMORY               memory;
    size_t                  outputBufferLength;

    status = WdfRequestRetrieveOutputMemory(Request, &memory);
    if( !NT_SUCCESS(status) ) {
        return status;
    }

    WdfMemoryGetBuffer(memory, &outputBufferLength);
    if (outputBufferLength < NumBytesToCopyFrom) {
        status = STATUS_INVALID_BUFFER_SIZE;
        return status;
    }

    status = WdfMemoryCopyFromBuffer(memory,
                                    0,
                                    SourceBuffer,
                                    NumBytesToCopyFrom);
    if( !NT_SUCCESS(status) ) {
        
        return status;
    }
    WdfRequestSetInformation(Request, NumBytesToCopyFrom);
    return status;
}

NTSTATUS
ReadReport(
    _In_  PQUEUE_CONTEXT    QueueContext,
    _In_  WDFREQUEST        Request,
    _Always_(_Out_)
          BOOLEAN*          CompleteRequest
    )
/*++

Routine Description:

    Handles IOCTL_HID_READ_REPORT for the HID collection. Normally the request
    will be forwarded to a manual queue for further process. In that case, the
    caller should not try to complete the request at this time, as the request
    will later be retrieved back from the manually queue and completed there.
    However, if for some reason the forwarding fails, the caller still need
    to complete the request with proper error code immediately.

Arguments:

    QueueContext - The object context associated with the queue

    Request - Pointer to  Request Packet.

    CompleteRequest - A boolean output value, indicating whether the caller
            should complete the request or not

Return Value:

    NT status code.

--*/
{
    NTSTATUS                status;
    inputReport54_t         report;
    BOOLEAN                 haveReport = FALSE;

    //
    // A report may have arrived while HIDCLASS had no read request pending
    // (for example the final contact-up report right after the previous
    // report was consumed).  Deliver that stored report immediately to this
    // new request instead of waiting for another touch interrupt, which
    // could be the next finger-down report and would overwrite the release.
    //
    WdfSpinLockAcquire(QueueContext->DeviceContext->InputReportLock);
    if (QueueContext->DeviceContext->InputReportPending) {
        report = QueueContext->DeviceContext->InputReport;
        QueueContext->DeviceContext->InputReportPending = FALSE;
        haveReport = TRUE;
    }
    WdfSpinLockRelease(QueueContext->DeviceContext->InputReportLock);

    if (haveReport) {
        status = RequestCopyFromBuffer(Request, &report, sizeof(report));
        *CompleteRequest = TRUE;
        return status;
    }

    //
    // forward the request to manual queue
    //
    status = WdfRequestForwardToIoQueue(
                            Request,
                            QueueContext->DeviceContext->ManualQueue);
    if( !NT_SUCCESS(status) ) {    
        *CompleteRequest = TRUE;
    }
    else {
        *CompleteRequest = FALSE;
    }

    return status;
}

NTSTATUS
GetFeature(
    _In_  PQUEUE_CONTEXT    QueueContext,
    _In_  WDFREQUEST        Request
    )
{
    NTSTATUS status;
    HID_XFER_PACKET packet;

    UNREFERENCED_PARAMETER(QueueContext);

    status = RequestGetHidXferPacket_ToReadFromDevice(Request, &packet);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (packet.reportId != TOUCH_REPORT_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    if (packet.reportBufferLen < sizeof(features)) {
        return STATUS_INVALID_BUFFER_SIZE;
    }

    RtlCopyMemory(packet.reportBuffer, &features, sizeof(features));
    WdfRequestSetInformation(Request, sizeof(features));
    return STATUS_SUCCESS;
}

NTSTATUS
SetFeature(
    _In_  PQUEUE_CONTEXT    QueueContext,
    _In_  WDFREQUEST        Request
    )
{
    NTSTATUS status;
    HID_XFER_PACKET packet;

    UNREFERENCED_PARAMETER(QueueContext);

    status = RequestGetHidXferPacket_ToWriteToDevice(Request, &packet);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (packet.reportId != TOUCH_REPORT_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    // Contact Count Maximum is static; nothing to program.
    WdfRequestSetInformation(Request, packet.reportBufferLen);
    return STATUS_SUCCESS;
}

NTSTATUS
GetInputReport(
    _In_  PQUEUE_CONTEXT    QueueContext,
    _In_  WDFREQUEST        Request
    )
{
    NTSTATUS status;
    HID_XFER_PACKET packet;
    inputReport54_t report;

    status = RequestGetHidXferPacket_ToReadFromDevice(Request, &packet);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (packet.reportId != TOUCH_REPORT_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    if (packet.reportBufferLen < sizeof(inputReport54_t)) {
        return STATUS_INVALID_BUFFER_SIZE;
    }

    WdfSpinLockAcquire(QueueContext->DeviceContext->InputReportLock);
    report = QueueContext->DeviceContext->InputReport;
    WdfSpinLockRelease(QueueContext->DeviceContext->InputReportLock);
    RtlCopyMemory(packet.reportBuffer, &report, sizeof(inputReport54_t));
    WdfRequestSetInformation(Request, sizeof(inputReport54_t));
    return STATUS_SUCCESS;
}

NTSTATUS
GetStringId(
    _In_  WDFREQUEST        Request,
    _Out_ ULONG            *StringId,
    _Out_ ULONG            *LanguageId
    )
/*++

Routine Description:

    Helper routine to decode IOCTL_HID_GET_INDEXED_STRING and IOCTL_HID_GET_STRING.

Arguments:

    Request - Pointer to Request Packet.

Return Value:

    NT status code.

--*/
{
    NTSTATUS                status;
    ULONG                   inputValue;


    WDF_REQUEST_PARAMETERS  requestParameters;

    //
    // IOCTL_HID_GET_STRING:                      // METHOD_NEITHER
    // IOCTL_HID_GET_INDEXED_STRING:              // METHOD_OUT_DIRECT
    //
    // The string id (or string index) is passed in Parameters.DeviceIoControl.
    // Type3InputBuffer. However, Parameters.DeviceIoControl.InputBufferLength
    // was not initialized by hidclass.sys, therefore trying to access the
    // buffer with WdfRequestRetrieveInputMemory will fail
    //
    // Another problem with IOCTL_HID_GET_INDEXED_STRING is that METHOD_OUT_DIRECT
    // expects the input buffer to be Irp->AssociatedIrp.SystemBuffer instead of
    // Type3InputBuffer. That will also fail WdfRequestRetrieveInputMemory.
    //
    // The solution to the above two problems is to get Type3InputBuffer directly
    //
    // Also note that instead of the buffer's content, it is the buffer address
    // that was used to store the string id (or index)
    //

    WDF_REQUEST_PARAMETERS_INIT(&requestParameters);
    WdfRequestGetParameters(Request, &requestParameters);

    inputValue = PtrToUlong(
        requestParameters.Parameters.DeviceIoControl.Type3InputBuffer);

    status = STATUS_SUCCESS;


    //
    // The least significant two bytes of the INT value contain the string id.
    //
    *StringId = (inputValue & 0x0ffff);

    //
    // The most significant two bytes of the INT value contain the language
    // ID (for example, a value of 1033 indicates English).
    //
    *LanguageId = (inputValue >> 16);
    return status;
}


NTSTATUS
GetIndexedString(
    _In_  WDFREQUEST        Request
    )
/*++

Routine Description:

    Handles IOCTL_HID_GET_INDEXED_STRING

Arguments:

    Request - Pointer to Request Packet.

Return Value:

    NT status code.

--*/
{
    NTSTATUS                status;
    ULONG                   languageId, stringIndex;

    status = GetStringId(Request, &stringIndex, &languageId);

    // While we don't use the language id, some minidrivers might.
    //
    UNREFERENCED_PARAMETER(languageId);

    if (NT_SUCCESS(status)) {

        if (stringIndex != SYNA3706_DEVICE_STRING_INDEX)
        {
            status = STATUS_INVALID_PARAMETER;
            
            return status;
        }

        status = RequestCopyFromBuffer(Request, SYNA3706_DEVICE_STRING, sizeof(SYNA3706_DEVICE_STRING));
    }
    return status;
}


NTSTATUS
GetString(
    _In_  WDFREQUEST        Request
    )
/*++

Routine Description:

    Handles IOCTL_HID_GET_STRING.

Arguments:

    Request - Pointer to Request Packet.

Return Value:

    NT status code.

--*/
{
    NTSTATUS                status;
    ULONG                   languageId, stringId;
    size_t                  stringSizeCb;
    PWSTR                   string;

    status = GetStringId(Request, &stringId, &languageId);

    // While we don't use the language id, some minidrivers might.
    //
    UNREFERENCED_PARAMETER(languageId);

    if (!NT_SUCCESS(status)) {
        return status;
    }

    switch (stringId){
    case HID_STRING_ID_IMANUFACTURER:
        stringSizeCb = sizeof(SYNA3706_MANUFACTURER_STRING);
        string = SYNA3706_MANUFACTURER_STRING;
        break;
    case HID_STRING_ID_IPRODUCT:
        stringSizeCb = sizeof(SYNA3706_PRODUCT_STRING);
        string = SYNA3706_PRODUCT_STRING;
        break;
    case HID_STRING_ID_ISERIALNUMBER:
        stringSizeCb = sizeof(SYNA3706_SERIAL_NUMBER_STRING);
        string = SYNA3706_SERIAL_NUMBER_STRING;
        break;
    default:
        status = STATUS_INVALID_PARAMETER;
        
        return status;
    }

    status = RequestCopyFromBuffer(Request, string, stringSizeCb);
    return status;
}


NTSTATUS
ManualQueueCreate(
    _In_  WDFDEVICE         Device,
    _Out_ WDFQUEUE          *Queue
    )
/*++
Routine Description:

    This function creates a manual I/O queue to receive IOCTL_HID_READ_REPORT
    forwarded from the device's default queue handler.

    The workflow is like this:

    - Hidclass.sys sends an ioctl to the miniport to read input report.

    - The request reaches the driver's default queue. As data may not be avaiable
      yet, the request is forwarded to a second manual queue temporarily.

    - Later, when the touch controller raises an interrupt, the ISR retrieves
      the pending request from the manual queue and completes it with the
      touch report.

    - Hidclass gets notified for the read request completion and return data to
      the caller.

Arguments:

    Device - Handle to a framework device object.

    Queue - Output pointer to a framework I/O queue handle, on success.

Return Value:

    NTSTATUS

--*/
{
    NTSTATUS                status;
    WDF_IO_QUEUE_CONFIG     queueConfig;
    WDF_OBJECT_ATTRIBUTES   queueAttributes;
    WDFQUEUE                queue;
    PMANUAL_QUEUE_CONTEXT   queueContext;
    
    WDF_IO_QUEUE_CONFIG_INIT(
                            &queueConfig,
                            WdfIoQueueDispatchManual);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
                            &queueAttributes,
                            MANUAL_QUEUE_CONTEXT);

    status = WdfIoQueueCreate(
                            Device,
                            &queueConfig,
                            &queueAttributes,
                            &queue);

    if( !NT_SUCCESS(status) ) {
        
        
        return status;
    }

    queueContext = GetManualQueueContext(queue);
    queueContext->Queue         = queue;
    queueContext->DeviceContext = GetDeviceContext(Device);

    *Queue = queue;
    return status;
}

void udelay(ULONG usec) {
    LARGE_INTEGER Interval;
    Interval.QuadPart = -10 * (LONGLONG)usec;
    KeDelayExecutionThread(KernelMode, FALSE, &Interval);
}

void msleep(ULONG msec) {
    udelay(msec * 1000);
}

NTSTATUS
OpenResetGpio(
    _In_ PDEVICE_CONTEXT pDevice
    )
{
    WDF_OBJECT_ATTRIBUTES targetAttributes;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    NTSTATUS status;
    DECLARE_UNICODE_STRING_SIZE(DevicePath, RESOURCE_HUB_PATH_SIZE);

    RESOURCE_HUB_CREATE_PATH_FROM_ID(
        &DevicePath,
        pDevice->ResetGpioId.LowPart,
        pDevice->ResetGpioId.HighPart);

    WDF_OBJECT_ATTRIBUTES_INIT(&targetAttributes);
    targetAttributes.ParentObject = pDevice->Device;

    status = WdfIoTargetCreate(
        pDevice->Device,
        &targetAttributes,
        &pDevice->ResetGpio);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
        &openParams,
        &DevicePath,
        (GENERIC_READ | GENERIC_WRITE));

    openParams.ShareAccess = 0;
    openParams.CreateDisposition = FILE_OPEN;
    openParams.FileAttributes = FILE_ATTRIBUTE_NORMAL;

    status = WdfIoTargetOpen(pDevice->ResetGpio, &openParams);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(pDevice->ResetGpio);
        pDevice->ResetGpio = NULL;
    }
    return status;
}

NTSTATUS
SetResetGpio(
    _In_ PDEVICE_CONTEXT pDevice
    )
{
    NTSTATUS status;
    UCHAR value;
    WDF_MEMORY_DESCRIPTOR inputDescriptor;
    WDF_MEMORY_DESCRIPTOR outputDescriptor;
    WDF_REQUEST_SEND_OPTIONS sendOptions;

    if (!pDevice->HasResetGpio || pDevice->ResetGpio == NULL) {
        return STATUS_SUCCESS;
    }

    value = 0;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputDescriptor, &value, 1);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outputDescriptor, &value, 1);
    WDF_REQUEST_SEND_OPTIONS_INIT(&sendOptions, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    sendOptions.Timeout = WDF_REL_TIMEOUT_IN_MS(1000);

    status = WdfIoTargetSendIoctlSynchronously(
        pDevice->ResetGpio,
        NULL,
        IOCTL_GPIO_WRITE_PINS,
        &inputDescriptor,
        &outputDescriptor,
        &sendOptions,
        NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    // Android's S3706 driver holds reset for 10 ms and waits 80 ms after
    // releasing it. Keep the longer release delay for the cold-boot case.
    msleep(10);

    value = 1;
    status = WdfIoTargetSendIoctlSynchronously(
        pDevice->ResetGpio,
        NULL,
        IOCTL_GPIO_WRITE_PINS,
        &inputDescriptor,
        &outputDescriptor,
        &sendOptions,
        NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    msleep(100);
    return STATUS_SUCCESS;
}

BOOLEAN
OnInterruptIsr(
    _In_  WDFINTERRUPT FxInterrupt,
    _In_  ULONG        MessageID
)
/*++

  Routine Description:

    This routine responds to interrupts generated by the H/W.
    It then waits indefinitely for the user to signal that
    the interrupt has been acknowledged, allowing the ISR to
    return. This ISR is called at PASSIVE_LEVEL.

  Arguments:

    Interrupt - a handle to a framework interrupt object
    MessageID - message number identifying the device's
        hardware interrupt message (if using MSI)

  Return Value:

    TRUE if interrupt recognized.

--*/
{
    BOOLEAN fInterruptRecognized = FALSE;
    WDFDEVICE device;
    PDEVICE_CONTEXT pDevice;
    NTSTATUS status;
    WDFREQUEST request;
    inputReport54_t    readReport;
    UNREFERENCED_PARAMETER(MessageID);

    device = WdfInterruptGetDevice(FxInterrupt);
    pDevice = GetDeviceContext(device);

    //
    // RMI4 (Synaptics S3706) touch report
    //
    {
        UINT16   f01 = 0;
        UINT16   attention = 0;
        BYTE     addr;
        BYTE     buf[8 * 10];
        int      n = 0;
        int      i;
        int      out;
        NTSTATUS st;
        USHORT   readLen;

        RtlZeroMemory(&readReport, sizeof(readReport));
        readReport.reportId = TOUCH_REPORT_ID;

        if (!g_F01_DataBase || !g_F12_DataBase) {
            return FALSE;
        }

        //
        // Reading F01 data clears the latched F01 interrupt. The device
        // status is the low byte, the interrupt status is the high byte.
        //
        addr = g_F01_DataBase;
        st = SpbWriteRead(pDevice, &addr, 1, &f01, 2, 0);
        if (!NT_SUCCESS(st)) {
            return FALSE;
        }

        // Only the F12 absolute-touch bit is enabled at start. If the
        // device latched anything else, leave it unclaimed rather than
        // looping on a source this driver does not service.
        if (((f01 >> 8) & RMI_F01_IRQ_TOUCH) == 0) {
            return FALSE;
        }

        // F12 attention = data_base + 3 (2 bytes, bits[9:0] = finger slots)
        addr = g_F12_DataBase + 3;
        st = SpbWriteRead(pDevice, &addr, 1, &attention, 2, 0);
        if (!NT_SUCCESS(st)) {
            return FALSE;
        }

        // Highest set slot + 1, same as the Android driver (slots are stable)
        attention &= 0x03FF;
        for (i = 9; i >= 0; i--) {
            if (attention & (1 << i)) { n = i + 1; break; }
        }

        //
        // Always read at least one object. On a release (attention == 0)
        // skipping this read leaves the F12 interrupt latched, and the
        // level-triggered GpioInt fires again forever. The Android driver
        // likewise reads at least 8 bytes in this case.
        //
        readLen = (n == 0) ? (USHORT)8 : (USHORT)(8 * n);
        addr = g_F12_DataBase;
        st = SpbWriteRead(pDevice, &addr, 1, buf, readLen, 0);
        if (!NT_SUCCESS(st)) {
            return FALSE;
        }

        if (n != 0) {
            out = 0;
            for (i = 0; i < n; i++) {
                USHORT xCoord;
                USHORT yCoord;

                // The F12 attention bit is the authoritative present mask;
                // status == 0 is an empty/invalid slot.  This matches the
                // Android/OPPO reference (attention && status != 0).
                if ((attention & (1 << i)) == 0) {
                    continue;
                }
                if (buf[i * 8] == 0) {
                    continue;
                }

                xCoord = ((buf[i * 8 + 2] & 0x0F) << 8) | buf[i * 8 + 1];
                yCoord = ((buf[i * 8 + 4] & 0x0F) << 8) | buf[i * 8 + 3];

                readReport.points[out * 6 + 0] = 0x07;      // Tip Switch | In Range | Confidence
                readReport.points[out * 6 + 1] = (BYTE)i;   // Contact Identifier = slot index
                readReport.points[out * 6 + 2] = xCoord & 0xFF;
                readReport.points[out * 6 + 3] = (xCoord >> 8) & 0xFF;
                readReport.points[out * 6 + 4] = yCoord & 0xFF;
                readReport.points[out * 6 + 5] = (yCoord >> 8) & 0xFF;
                out++;
            }
            readReport.DIG_TouchScreenContactCount = (BYTE)out;
        } else {
            //
            // Windows releases a HID touch contact on an explicit Tip Switch
            // = 0 point.  A report with Contact Count 0 can leave the last
            // contact active (and the next touch then becomes a move of that
            // old contact).  The Synaptics Windows references (s3910/atoll)
            // send a leave point in this all-up case.
            //
            readReport.points[0] = 0x06; // In Range + Confidence, Tip Switch off
            readReport.points[1] = 0x00; // contact identifier
            readReport.DIG_TouchScreenContactCount = 1;
        }

        //
        // Keep the latest report and mark it pending.  If HIDCLASS has no
        // read request pending right now, ReadReport will hand this report
        // to the next request instead of losing it to a later touch report.
        //
        WdfSpinLockAcquire(pDevice->InputReportLock);
        pDevice->InputReport = readReport;
        pDevice->InputReportPending = TRUE;
        WdfSpinLockRelease(pDevice->InputReportLock);

        status = WdfIoQueueRetrieveNextRequest(
            pDevice->ManualQueue,
            &request);

        if (NT_SUCCESS(status)) {
            inputReport54_t reportToSend;
            BOOLEAN haveReport = FALSE;

            WdfSpinLockAcquire(pDevice->InputReportLock);
            if (pDevice->InputReportPending) {
                reportToSend = pDevice->InputReport;
                pDevice->InputReportPending = FALSE;
                haveReport = TRUE;
            }
            WdfSpinLockRelease(pDevice->InputReportLock);

            if (!haveReport) {
                //
                // A concurrent ReadReport consumed the pending report after
                // this request was dequeued.  Complete it with the report
                // we just read; a duplicate is preferable to a lost request.
                //
                reportToSend = readReport;
            }

            status = RequestCopyFromBuffer(request,
                &reportToSend,
                sizeof(reportToSend));
            WdfRequestComplete(request, status);
        }

        fInterruptRecognized = TRUE;
    }

    return fInterruptRecognized;
}

NTSTATUS
SpbDeviceOpen(
    _In_  PDEVICE_CONTEXT  pDevice
)
{
#if TOUCH_DIAG_SKIP_SPB_OPEN
    UNREFERENCED_PARAMETER(pDevice);
    pDevice->SpbOpened = FALSE;
    pDevice->TouchIrqEnabled = FALSE;
    return STATUS_SUCCESS;
#else
    WDF_IO_TARGET_OPEN_PARAMS  openParams;
    NTSTATUS status;
    DECLARE_UNICODE_STRING_SIZE(DevicePath, RESOURCE_HUB_PATH_SIZE);
    RESOURCE_HUB_CREATE_PATH_FROM_ID(
        &DevicePath,
        pDevice->PeripheralId.LowPart,
        pDevice->PeripheralId.HighPart);

    //
    // Open a handle to the SPB controller.
    //

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
        &openParams,
        &DevicePath,
        (GENERIC_READ | GENERIC_WRITE));

    openParams.ShareAccess = 0;
    openParams.CreateDisposition = FILE_OPEN;
    openParams.FileAttributes = FILE_ATTRIBUTE_NORMAL;

    status = WdfIoTargetOpen(
        pDevice->SpbController,
        &openParams);

    if (!NT_SUCCESS(status))
    {
        goto exit;
    }
    pDevice->SpbOpened = TRUE;
    pDevice->TouchIrqEnabled = FALSE;

#if !TOUCH_DIAG_SKIP_RESET
    status = SetResetGpio(pDevice);
    if (!NT_SUCCESS(status))
    {
        goto exit;
    }
#endif

#if !TOUCH_DIAG_SKIP_I2C
    //
    // RMI4 (Synaptics S3706) initialization
    //
    {
        BYTE     w[2];
        BYTE     buf[4];
        BYTE     addr;
        BYTE     tmp;
        NTSTATUS st;

        // Reset cached PDT bases. A failed re-start must not keep an old
        // interrupt configuration.
        g_F12_DataBase = 0;
        g_F01_DataBase = 0;
        g_F01_Ctrl00   = 0;
        g_F01_Ctrl01   = 0;

        // select page 0
        w[0] = 0xFF; w[1] = 0x00;
        st = SpbDeviceWrite(pDevice, w, 2);
        if (!NT_SUCCESS(st)) {
            status = st;
            goto exit;
        }
        if (g_TouchDiagI2cStage <= 1) {
            status = STATUS_SUCCESS;
            goto exit;
        }
        msleep(10);

        // F12 (2D touch) PDT @ 0xDD: query/cmd/ctrl/data
        addr = 0xDD;
        st = SpbWriteRead(pDevice, &addr, 1, buf, 4, 0);
        if (NT_SUCCESS(st) &&
            buf[0] != 0xFF && buf[1] != 0xFF &&
            buf[2] != 0xFF && buf[3] != 0xFF) {
            g_F12_DataBase = buf[3];
        }

        // F01 (RMI device control) PDT @ 0xE3: query/cmd/ctrl/data
        addr = 0xE3;
        st = SpbWriteRead(pDevice, &addr, 1, buf, 4, 0);
        if (NT_SUCCESS(st) &&
            buf[0] != 0xFF && buf[1] != 0xFF &&
            buf[2] != 0xFF && buf[3] != 0xFF) {
            g_F01_DataBase = buf[3];
            g_F01_Ctrl00   = buf[2];
            g_F01_Ctrl01   = buf[2] + 1;
        }

        pDevice->ReportDescriptor = G_DefaultReportDescriptor;

        // No RMI4 PDT -> either the panel is held in reset or I2C is wrong.
        // Fail the start so Device Manager shows a problem instead of a HID
        // touch device that never reports.
        if (!g_F12_DataBase || !g_F01_DataBase || !g_F01_Ctrl00) {
            status = STATUS_IO_DEVICE_ERROR;
            goto exit;
        }

        if (g_TouchDiagI2cStage <= 2) {
            status = STATUS_SUCCESS;
            goto exit;
        }

        // Leave sleep mode and tell the controller the host has configured
        // it. Both the Android driver (configuration_init) and rmi_f01 do
        // this before enabling interrupts. Without it the device can stay
        // "unconfigured" and keep its attention line asserted.
        addr = g_F01_Ctrl00;
        st = SpbWriteRead(pDevice, &addr, 1, &tmp, 1, 0);
        if (!NT_SUCCESS(st)) {
            status = st;
            goto exit;
        }
        tmp = (BYTE)((tmp & 0xF8) | 0x80);
        w[0] = g_F01_Ctrl00; w[1] = tmp;
        st = SpbDeviceWrite(pDevice, w, 2);
        if (!NT_SUCCESS(st)) {
            status = st;
            goto exit;
        }

        // Clear pending interrupt bits.
        addr = g_F01_DataBase + 1;
        st = SpbWriteRead(pDevice, &addr, 1, &tmp, 1, 0);
        if (!NT_SUCCESS(st)) {
            status = st;
            goto exit;
        }

        // If the device still reports unconfigured, do not enable its
        // interrupt: that condition can hold the attention line low.
        addr = g_F01_DataBase;
        st = SpbWriteRead(pDevice, &addr, 1, &tmp, 1, 0);
        if (!NT_SUCCESS(st)) {
            status = st;
            goto exit;
        }
        if (tmp & 0x80) {
            status = STATUS_IO_DEVICE_ERROR;
            goto exit;
        }

        // Write the F01 interrupt-control register.
        w[0] = g_F01_Ctrl01;
#if TOUCH_DIAG_NO_IRQ
        // Diagnostic: keep the controller's own INT output disabled; the
        // WDF/GPIO interrupt is also not enabled below.
        w[1] = 0x00;
#else
        // Enable only the F12 absolute-touch source. The previous 0x7F
        // enabled every RMI source (relative data, buttons, health), none
        // of which this driver services.
        w[1] = RMI_F01_IRQ_TOUCH;
#endif
        st = SpbDeviceWrite(pDevice, w, 2);
        if (!NT_SUCCESS(st)) {
            status = st;
            goto exit;
        }
#if !TOUCH_DIAG_NO_IRQ
        pDevice->TouchIrqEnabled = TRUE;
#endif
    }
#else
    g_F12_DataBase = 0;
    g_F01_DataBase = 0;
    g_F01_Ctrl00   = 0;
    g_F01_Ctrl01   = 0;
    pDevice->ReportDescriptor = G_DefaultReportDescriptor;
#endif

    // Enable the interrupt only when the ACPI GpioInt was translated.
#if !TOUCH_DIAG_NO_IRQ && !TOUCH_DIAG_SKIP_I2C && !TOUCH_DIAG_SKIP_RESET
    if (pDevice->Interrupt != NULL) {
        WdfInterruptEnable(pDevice->Interrupt);
    }
#endif

exit:
    return status;
#endif
}
VOID
SpbDeviceClose(
    _In_  PDEVICE_CONTEXT  pDevice
)
{
    if (pDevice->Interrupt != NULL) {
        WdfInterruptDisable(pDevice->Interrupt);
    }

    if (pDevice->SpbOpened) {
        if (pDevice->TouchIrqEnabled && g_F01_Ctrl01) {
            BYTE w[2];
            w[0] = g_F01_Ctrl01;
            w[1] = 0x00;
            (VOID)SpbDeviceWrite(pDevice, w, 2);
            pDevice->TouchIrqEnabled = FALSE;
        }
        WdfIoTargetClose(pDevice->SpbController);
        pDevice->SpbOpened = FALSE;
    }
}
NTSTATUS
SpbDeviceWrite(
    _In_ PDEVICE_CONTEXT pDevice,
    _In_ PVOID pInputBuffer,
    _In_ size_t inputBufferLength
)
{
    WDF_MEMORY_DESCRIPTOR  inMemoryDescriptor;
    ULONG_PTR  bytesWritten = (ULONG_PTR)NULL;
    NTSTATUS status;
    WDF_REQUEST_SEND_OPTIONS sendOptions;


    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inMemoryDescriptor,
        pInputBuffer,
        (ULONG)inputBufferLength);

    WDF_REQUEST_SEND_OPTIONS_INIT(&sendOptions, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    sendOptions.Timeout = WDF_REL_TIMEOUT_IN_MS(1000);

    status = WdfIoTargetSendWriteSynchronously(
        pDevice->SpbController,
        NULL,
        &inMemoryDescriptor,
        NULL,
        &sendOptions,
        &bytesWritten
    );

    return status;
}

NTSTATUS
_SpbSequence(
	_In_                        PDEVICE_CONTEXT pDevice,
	_In_reads_(SequenceLength)  PVOID        Sequence,
	_In_                        SIZE_T       SequenceLength,
	_Out_                       PULONG       BytesReturned,
	_In_                        ULONG        Timeout
)
/*++
  Routine Description:
	This routine forwards a sequence request to the SPB I/O target
  Arguments:
	FxIoTarget      - The SPB IoTarget to which to send the IOCTL/Read/Write
	Sequence        - Pointer to a list of sequence transfers
	SequenceLength  - Length of sequence transfers
	BytesReturned   - The number of bytes transferred in the actual transaction
	Timeout         - The timeout associated with this transfer
						Default is HIDI2C_REQUEST_DEFAULT_TIMEOUT second
						0 means no timeout
  Return Value:
	NTSTATUS Status indicating success or failure
--*/
{
	NTSTATUS status;

	//
	// Create preallocated WDFMEMORY.
	//    
	WDFMEMORY memorySequence = NULL;

	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);

	status = WdfMemoryCreatePreallocated(
		&attributes,
		Sequence,
		SequenceLength,
		&memorySequence);

	if (!NT_SUCCESS(status))
	{
		goto exit;
	}

	WDF_MEMORY_DESCRIPTOR memoryDescriptor;
	WDF_MEMORY_DESCRIPTOR_INIT_HANDLE(
		&memoryDescriptor,
		memorySequence,
		NULL);

	ULONG_PTR bytes = 0;

	if (Timeout == 0)
	{
		//
		// Send the SPB sequence IOCTL without a timeout set
		//

		status = WdfIoTargetSendIoctlSynchronously(
			pDevice->SpbController,
			NULL,
			IOCTL_SPB_EXECUTE_SEQUENCE,
			&memoryDescriptor,
			NULL,
			NULL,
			&bytes);
	}
	else
	{
		//
		// Set a request timeout
		//
		WDF_REQUEST_SEND_OPTIONS sendOptions;
		WDF_REQUEST_SEND_OPTIONS_INIT(&sendOptions, WDF_REQUEST_SEND_OPTION_TIMEOUT);
		sendOptions.Timeout = WDF_REL_TIMEOUT_IN_SEC(Timeout);

		//
		// Send the SPB sequence IOCTL.
		//

		status = WdfIoTargetSendIoctlSynchronously(
			pDevice->SpbController,
			NULL,
			IOCTL_SPB_EXECUTE_SEQUENCE,
			&memoryDescriptor,
			NULL,
			&sendOptions,
			&bytes);
	}

	if (!NT_SUCCESS(status))
	{
		goto exit;
	}

	// 
	// Copy the number of bytes transmitted over the bus
	// The controller needs to support querying for actual bytes 
	// for each transaction
	//

	*BytesReturned = (ULONG)bytes;

exit:

	if (memorySequence != NULL)
	{
		WdfObjectDelete(memorySequence);
	}
	return status;
}

NTSTATUS
SpbWriteRead(
	_In_                            PDEVICE_CONTEXT pDevice,
	_In_reads_(SendLength)          PVOID           SendData,
	_In_                            USHORT          SendLength,
	_Out_writes_(Length)            PVOID           Data,
	_In_                            USHORT          Length,
	_In_                            ULONG           DelayUs
)
/*++
  Routine Description:
	This routine forwards a write-read sequence to the SPB I/O target
  Arguments:
	pDevice         -       Pointer to the current device context
	SendData                The first byte buffer containing the data
	SendLength              The length of the first byte buffer data
	Data                    The second byte buffer containing the data
	Length                  The length of the second byte buffer data
	DelayUs                 The delay between calls
  Return Value:
	NTSTATUS Status indicating success or failure
--*/
{
	NTSTATUS status;

	NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

	if (SendData == NULL || SendLength <= 0 ||
		Data == NULL || Length <= 0)
	{
		status = STATUS_INVALID_PARAMETER;

		goto exit;
	}

	//
	// Compact the adjacent writes of the two register accesses into a 
	// single write transfer list entry without restarts between them.
	//
	//SPB_TRANSFER_BUFFER_LIST_ENTRY BufferListFirst[1];
	//BufferListFirst[0].Buffer = SendData;
	//BufferListFirst[0].BufferCb = SendLength;

	//
	// Build the SPB sequence
	//
	SPB_TRANSFER_LIST_AND_ENTRIES(2)    sequence;
	SPB_TRANSFER_LIST_INIT(&(sequence.List), 2);

	{
		//
		// PreFAST cannot figure out the SPB_TRANSFER_LIST_ENTRY
		// "struct hack" size but using an index variable quiets 
		// the warning. This is a false positive from OACR.
		// 

		ULONG index = 0;

		sequence.List.Transfers[index] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
			SpbTransferDirectionToDevice,
			0,
			SendData,
			SendLength);

		sequence.List.Transfers[index + 1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
			SpbTransferDirectionFromDevice,
			DelayUs,
			Data,
			Length);
	}

	//
	// Send the read as a Sequence request to the SPB target
	// 
	ULONG bytesReturned = 0;
	// RMI4 transactions are short; 100 seconds let a dead I2C target hang the
	// device start or ISR for far too long.
	status = _SpbSequence(pDevice, &sequence, sizeof(sequence), &bytesReturned, 1);

	if (!NT_SUCCESS(status))
	{
		goto exit;
	}

	//
	// Check if this is a "short transaction" i.e. the sequence
	// resulted in lesser bytes transmitted/received than expected
	//
	ULONG expectedLength = SendLength + Length;
	if (bytesReturned < expectedLength)
	{
		status = STATUS_DEVICE_PROTOCOL_ERROR;

		goto exit;
	}

exit:

	return status;
}
