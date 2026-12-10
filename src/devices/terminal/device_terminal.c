/*
 * device_terminal.c - Terminal device: input queue, output and IOX register handling.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (c) 2025 Ronny Hansen
 *
 * This file is originated from the nd100x project and the RetroCore project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program (in the main directory of the nd100em
 * distribution in the file COPYING); if not, see <http://www.gnu.org/licenses/>.
 */


#include "device_terminal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../devices_types.h"
#include "../devices_protos.h"

/* cpu.c: the emulator's real-time instruction rate in MHz (0.5275 unless --throttle sets
 * another). The 20 ms clock (device_rtc.c TICKS_20MS) is built on the same rate. */
extern double cpu_throttle_get_mhz(void);

/* Line speed of every terminal, the speed switch (terminal_set_baud). */
static double s_terminal_baud = TERMINAL_DEFAULT_BAUD;


// Device definitions array
static const DeviceDefinition device_definitions[] = {
    // Group 1 (starts at offset 0)
    {0300, 01, 01, "CONSOLE TERMINAL - TERMINAL 1"},
    {0310, 0121, 011, "TERMINAL 2/ TET15"},
    {0320, 0122, 042, "TERMINAL 3/ TET14"},
    {0330, 0123, 043, "TERMINAL 4/ TET13"},
    {0340, 044, 044, "TERMINAL 5/ TET12"},
    {0350, 045, 045, "TERMINAL 6/ TET11"},
    {0360, 046, 046, "TERMINAL 7/ TET10"},
    {0370, 047, 047, "TERMINAL 8/ TET9"},

    // Group 9
    {01300, 050, 060, "TERMINAL 9"},
    {01310, 051, 061, "TERMINAL 10"},
    {01320, 052, 062, "TERMINAL 11"},
    {01330, 053, 063, "TERMINAL 12"},
    {01340, 054, 064, "TERMINAL 13"},
    {01350, 055, 065, "TERMINAL 14"},
    {01360, 056, 066, "TERMINAL 15"},
    {01370, 057, 067, "TERMINAL 16"},

    // Group 17
    {0200, 060, 07, "TERMINAL 17"},
    {0210, 061, 017, "TERMINAL 18"},
    {0220, 062, 052, "TERMINAL 19"},
    {0230, 063, 053, "TERMINAL 20"},
    {0240, 064, 054, "TERMINAL 21"},
    {0250, 065, 055, "TERMINAL 22"},
    {0260, 066, 056, "TERMINAL 23"},
    {0270, 067, 057, "TERMINAL 24"},

    // Group 25
    {01200, 070, 070, "TERMINAL 25"},
    {01210, 071, 071, "TERMINAL 26"},
    {01220, 072, 072, "TERMINAL 27"},
    {01230, 073, 073, "TERMINAL 28"},
    {01240, 074, 074, "TERMINAL 29/PHOTOS.1"},
    {01250, 075, 075, "TERMINAL 30/PHOTOS.2"},
    {01260, 076, 076, "TERMINAL 31/PHOTOS.3"},
    {01270, 077, 077, "TERMINAL 32/PHOTOS.4"},

    // Group 33
    {0640, 0124, 01040, "TERMINAL 33"},
    {0650, 0125, 01041, "TERMINAL 34"},
    {0660, 0126, 01042, "TERMINAL 35"},
    {0670, 0127, 01043, "TERMINAL 36"},

    // Group 37
    {01100, 0130, 01044, "TERMINAL 37"},
    {01110, 0131, 01045, "TERMINAL 38"},
    {01120, 0132, 01046, "TERMINAL 39"},
    {01130, 0133, 01047, "TERMINAL 40"},
    {01140, 0134, 01050, "TERMINAL 41"},
    {01150, 0135, 01051, "TERMINAL 42"},
    {01160, 0136, 01052, "TERMINAL 43"},
    {01170, 0137, 01053, "TERMINAL 44"},

    // Group 45
    {01400, 0140, 01054, "TERMINAL 45"},
    {01410, 0141, 01055, "TERMINAL 46"},
    {01420, 0142, 01056, "TERMINAL 47"},
    {01430, 0143, 01057, "TERMINAL 48"},

    // Group 49
    {01500, 0144, 01060, "TERMINAL 49"},
    {01510, 0145, 01061, "TERMINAL 50"},
    {01520, 0146, 01062, "TERMINAL 51"},
    {01530, 0147, 01063, "TERMINAL 52"}};

static const size_t num_device_definitions = sizeof(device_definitions) / sizeof(DeviceDefinition);

// Forward declaration of write_end
static bool write_end(void *context, int param);
static void apply_carrier(TerminalData *data);


static void terminal_reset(Device *self)
{
    TerminalData *data = (TerminalData *)self->deviceData;
    if (!data)
    {
        return;
    }

    // Clear input status and make device active
    data->inputStatus.raw = 0;
    data->inputStatus.bits.deviceActivated = true;
    data->inputStatus.bits.deviceReadyForTransfer = false;

    // Clear output status
    data->outputStatus.raw = 0;
    data->outputStatus.bits.readyForTransfer = true;
    apply_carrier(data);

    // Clear other
}

/* Tick has work only while a character waits in the input queue. The character
 * at the head of the queue is on the line: it reaches the UART when its line
 * time (terminal_char_ticks) has passed. With the queue empty there is nothing
 * on the line, so tick is not called. */
static bool terminal_tick_needed(Device *self)
{
    TerminalData *data = (TerminalData *)self->deviceData;
    return data != NULL && data->inputQueue.count > 0;
}

static uint16_t terminal_tick(Device *self)
{
    if (!self)
    {
        return 0;
    }

    TerminalData *data = (TerminalData *)self->deviceData;
    if (!data)
    {
        return 0;
    }

    // Process I/O delays
    dev_tick_io_delay(self);

    // The character at the head of the input queue is on the line. A real
    // terminal cannot send faster than the line carries the bits: one start bit,
    // the data bits, the parity bit and the stop bits at the line speed
    // (ND-06.016.01 B.1, IOX 303). Until 2026-11-04 a character came every 100
    // instructions, about ten times a 9600-baud line, and a long typed line could
    // overflow SINTRAN's 64-character input ring buffer (DTxxR MAX) while the
    // command reader was busy: BUGS.md T1.
    //
    // The input channel does not wait for the output channel. "Each channel is
    // controlled independently and contains its own set of control, status and
    // data registers" (ND-06.016.01, Example 2: Terminal Interface), and input
    // status bit 3 "is never given if MOPC is active" (B.1, IOX 302) - MOPC, not a
    // busy output, is the only thing named that holds it back. Until 2026-11-08 a
    // key also waited here for output ready, a condition from the first commit
    // that no manual gives.
    if (data->inputQueue.count > 0)
    {
        if (!data->lineTimed)
        {
            data->lineTicksLeft = terminal_char_ticks(self);
            data->lineTimed = true;
        }
        if (data->lineTicksLeft > 0)
        {
            data->lineTicksLeft--;
        }

        if ((data->lineTicksLeft == 0) && (!data->inputStatus.bits.deviceReadyForTransfer))
        {

            uint16_t value = data->inputQueue.buffer[data->inputQueue.head];
            data->inputQueue.head = (data->inputQueue.head + 1) % TERMINAL_QUEUE_SIZE;
            data->inputQueue.count--;
            terminal_input_trace('C', self, (uint8_t)value);
            data->lineTimed = false; // the next character's line time starts now

            // Process character based on length
            switch (data->inputControl.bits.characterLength) // 0=8, 1=7, 2=6, 3=5)
            {
            case 0: // 8 bits
                value &= 0xFF;
                if (dev_get_odd_parity(value) == 1)
                {
                    value |= (1 << 7);
                }
                break;

            case 1: // 7 bits
                value &= 0x7F;
                if (data->inputControl.bits.parityGeneration)
                {
                    if (dev_get_odd_parity(value) == 1)
                    {
                        value |= (1 << 7);
                    }
                }
                break;

            case 2: // 6 bits
                value &= 0x3F;
                break;

            case 3: // 5 bits
                value &= 0x1F;
                break;
            default:
                break;
            }

            data->uartInputBuf = value;
            data->inputStatus.bits.deviceReadyForTransfer = true;
            dev_set_interrupt_status(self,
                                     data->inputStatus.bits.interruptEnabled &&
                                         data->inputStatus.bits.deviceReadyForTransfer,
                                     12);
            if (data->inputListener)
            {
                data->inputListener(self, data->inputListenerContext);
            }
        }
    }

    return self->interruptBits;
}

static uint16_t terminal_read(Device *self, uint32_t address)
{
    if (!self)
    {
        return 0;
    }

    TerminalData *data = (TerminalData *)self->deviceData;
    uint16_t value = 0;
    uint32_t reg = dev_register_address(self, address);

    switch (reg)
    {
    case TERMINAL_READ_INPUT_DATA:
        value = data->uartInputBuf;
        terminal_input_trace('R', self, value);

        data->uartInputBuf = 0;
        data->inputStatus.bits.deviceReadyForTransfer = false;

        dev_set_interrupt_status(self,
                                 data->inputStatus.bits.interruptEnabled &&
                                     data->inputStatus.bits.deviceReadyForTransfer,
                                 12);

        break;

    case TERMINAL_READ_INPUT_STATUS:
        value = data->inputStatus.raw;
        break;

    case TERMINAL_READ_RETURN0:
        value = 0;
        break;

    case TERMINAL_READ_OUTPUT_STATUS:
        value = data->outputStatus.raw;
        break;
    default:
        break;
    }

    if (Log_IsEnabled(LOG_CAT_TERM, LOG_DEBUG))
    {
        if (reg != TERMINAL_READ_INPUT_DATA)
        {
            log_write(LOG_CAT_TERM, LOG_DEBUG, "Terminal Reading from address: %o value: %o\n",
                      address, value);
        }
    }

    return value;
}

// Load the input control word: interrupt/activate bits into the input
// status, device clear, and clearing of the error bits.
static void terminal_write_input_control(Device *self, TerminalData *data, uint16_t value)
{
    // make a copy of the control word
    data->inputControl.raw = value;

    // Update status register
    data->inputStatus.bits.interruptEnabled = data->inputControl.bits.interruptEnabled;
    data->inputStatus.bits.deviceActivated = data->inputControl.bits.deviceActivated;

    // Trigger interrupt ?
    dev_set_interrupt_status(self,
                             data->inputStatus.bits.interruptEnabled &&
                                 data->inputStatus.bits.deviceReadyForTransfer,
                             12);

    if (data->inputControl.bits.deviceClear)
    {
        // Clear input status
        data->inputStatus.raw = 0;
        data->inputStatus.bits.deviceActivated = true;

        // Clear output status
        data->outputStatus.raw = 0;
        data->outputStatus.bits.readyForTransfer = true;
        apply_carrier(data);
    }

    // Clear errors
    data->inputStatus.bits.framingError = false;
    data->inputStatus.bits.parityError = false;
    data->inputStatus.bits.overrunError = false;
}

static void terminal_write(Device *self, uint32_t address, uint16_t value)
{
    if (!self)
    {
        return;
    }

    TerminalData *data = (TerminalData *)self->deviceData;
    uint32_t reg = dev_register_address(self, address);

    if (Log_IsEnabled(LOG_CAT_TERM, LOG_DEBUG))
    {
        if (reg != TERMINAL_WRITE_DATA)
        {
            log_write(LOG_CAT_TERM, LOG_DEBUG, "Terminal Writing value: %o to address: %o\n", value,
                      address);
        }
    }

    switch (reg)
    {
    case TERMINAL_WRITE_NO_OPERATION:
        // Do nothing
        break;

    case TERMINAL_WRITE_INPUT_CONTROL:
        terminal_input_trace('I', self, value);
        terminal_write_input_control(self, data, value);
        break;

    case TERMINAL_WRITE_DATA:
        if (value == 0)
        {
            break;
        }

        char c = (char)(value);
        terminal_input_trace('W', self, (uint8_t)value);

        // seems like we need to strip the parity bit always
        //if (data->inputControl.bits.characterLength != 0)

        c &= 0x7F;

        // Clear interrupt status
        data->outputStatus.bits.readyForTransfer = false;
        dev_set_interrupt_status(self,
                                 data->outputStatus.bits.interruptEnabled &&
                                     data->outputStatus.bits.readyForTransfer,
                                 10);

        if (data->inputControl.bits.testMode)
        {
            // In test mode, echo the character back with parity
            terminal_queue_key_code(self, c);
        }
        else
        {
            // Use character device callback if available
            if (self->deviceClass == DEVICE_CLASS_CHARACTER && self->charCallbacks.outputFunc)
            {
                dev_output_character(self, c);
            }
            else
            {
                /* No callback set: this is an emulated-terminal byte, not a
                 * diagnostic, so it goes straight to stdout and never through
                 * the logger. */
                (void)fputc(c, stdout);
            }
        }

        // Simulate transfer delay
        dev_queue_io_delay(self, IODELAY_TERMINAL, write_end, self->identCode,
                           self->interruptLevel);
        break;

    case TERMINAL_WRITE_SET_OUTPUT_CONTROL:
        // make a copy of the control word
        data->outputControl.raw = value;

        // Update status register
        data->outputStatus.bits.interruptEnabled = data->outputControl.bits.interruptEnabled;

        // Trigger interrupt ?
        dev_set_interrupt_status(self,
                                 data->outputStatus.bits.interruptEnabled &&
                                     data->outputStatus.bits.readyForTransfer,
                                 10);
        break;
    default:
        break;
    }
}

static uint16_t terminal_ident(Device *self, uint16_t level)
{
    if (!self)
    {
        return 0;
    }

    if ((self->interruptBits & (1 << level)) != 0)
    {
        TerminalData *data = (TerminalData *)self->deviceData;
        if (level == 12)
        { // input
            data->inputStatus.bits.interruptEnabled = false;
        }
        else if (level == 10)
        { // output
            data->outputStatus.bits.interruptEnabled = false;
        }
        dev_set_interrupt_status(self, false, level);
        return self->identCode;
    }
    return 0;
}

static bool write_end(void *context, int param)
{
    (void)param;
    Device *self = (Device *)context;
    if (!self)
    {
        return false;
    }

    TerminalData *data = (TerminalData *)self->deviceData;
    if (!data)
    {
        return false;
    }

    data->outputStatus.bits.readyForTransfer = true;

    dev_set_interrupt_status(
        self, data->outputStatus.bits.interruptEnabled && data->outputStatus.bits.readyForTransfer,
        10);

    return false;
}

// The console input trace (device_terminal.h, terminal_input_trace). Opened on first use; a
// line is flushed at once, so a stall can be read from the file while the emulator still runs.
static FILE *s_input_trace = NULL;
static int s_input_trace_checked = 0;

void terminal_input_trace(char step, const Device *self, uint16_t value)
{
    if (!s_input_trace_checked)
    {
        s_input_trace_checked = 1;
        const char *name = getenv("ND100X_INPUT_TRACE");
        if (name && name[0])
        {
            s_input_trace = fopen(name, "w");
        }
    }
    if (!s_input_trace)
    {
        return;
    }
    // I carries the whole 16-bit control word; every other step a byte.
    fprintf(s_input_trace, step == 'I' ? "%c %06o %06o\n" : "%c %06o %03o\n", step,
            self ? (unsigned)self->startAddress : 0u, (unsigned)value);
    fflush(s_input_trace);
}

// Status bit 11 shows the line signal (carrier) as it is now, in the input AND the output status
// register (ND-06.016.01 B.2.2: output bit 11 "As for input channel"). It is not a latched flag,
// so a device clear or reset must not make a dead line look alive: put it back from noCarrier.
// SINTRAN's write path (DWRITE in MP-P2-TERM-DRIV.NPL) reads it from the output status.
static void apply_carrier(TerminalData *data)
{
    data->inputStatus.bits.carrierMissing = data->noCarrier ? 1 : 0;
    data->outputStatus.bits.carrierMissing = data->noCarrier ? 1 : 0;
}

// The line lost (missing = true) or got back its carrier: a telnet client went away or connected.
// When it is lost, a space is queued: SINTRAN's input path (TIAPD) reads the carrier bit only when
// a character is ready, then marks the line broken and restarts the waiting program 2 s later.
// Same as RetroCore's NDBusTerminal.
void terminal_set_carrier(Device *self, bool missing)
{
    if (!self)
    {
        return;
    }
    TerminalData *data = (TerminalData *)self->deviceData;
    if (!data)
    {
        return;
    }

    data->noCarrier = missing;
    apply_carrier(data);

    if (missing)
    {
        terminal_queue_key_code(self, (uint8_t)0x20);
    }
}

// Add QueueKeyCode implementation
void terminal_queue_key_code(Device *self, uint8_t keycode)
{
    if (!self)
    {
        return;
    }

    TerminalData *data = (TerminalData *)self->deviceData;
    if (!data)
    {
        return;
    }

    // Check if queue is full
    if (data->inputQueue.count >= TERMINAL_QUEUE_SIZE)
    {
        data->inputStatus.bits.overrunError = true;
        terminal_input_trace('O', self, keycode);
        return;
    }
    terminal_input_trace('Q', self, keycode);

    // Add keycode to queue
    data->inputQueue.buffer[data->inputQueue.tail] = keycode;
    data->inputQueue.tail = (data->inputQueue.tail + 1) % TERMINAL_QUEUE_SIZE;
    data->inputQueue.count++;
    dev_request_tick();
}

size_t terminal_input_room(Device *self)
{
    if (!self || !self->deviceData)
    {
        return 0;
    }
    TerminalData *data = (TerminalData *)self->deviceData;
    size_t count = data->inputQueue.count;
    return (count >= TERMINAL_QUEUE_SIZE) ? 0 : (TERMINAL_QUEUE_SIZE - count);
}

void terminal_set_input_listener(Device *self, void (*fn)(Device *self, void *context), void *context)
{
    TerminalData *data = self ? (TerminalData *)self->deviceData : NULL;
    if (data)
    {
        data->inputListener = fn;
        data->inputListenerContext = context;
    }
}

int terminal_take_queued_key(Device *self)
{
    if (!self || !self->deviceData)
    {
        return -1;
    }
    TerminalData *data = (TerminalData *)self->deviceData;
    if (data->inputQueue.count == 0)
    {
        return -1;
    }
    const int key = data->inputQueue.buffer[data->inputQueue.head];
    data->inputQueue.head = (data->inputQueue.head + 1) % TERMINAL_QUEUE_SIZE;
    data->inputQueue.count--;
    data->lineTimed = false; /* the next key's line time starts when it is at the head */
    return key;
}

void terminal_set_baud(double baud)
{
    if (baud > 0.0)
    {
        s_terminal_baud = baud;
    }
}

double terminal_get_baud(void)
{
    return s_terminal_baud;
}

uint32_t terminal_char_ticks(Device *self)
{
    if (!self || !self->deviceData)
    {
        return 1;
    }
    TerminalData *data = (TerminalData *)self->deviceData;

    // Bits on the line, counted in half bits because 5-bit characters with bit 13
    // = 0 have 1.5 stop bits (ND-06.016.01 B.1, IOX 303):
    //   bits 11-12: 0 = 8, 1 = 7, 2 = 6, 3 = 5 data bits;
    //   bit 13: 1 = one stop bit, 0 = two (1.5 for 5 bits);
    //   bit 14: 1 = a parity bit is added.
    uint32_t dataBits = 8u - data->inputControl.bits.characterLength;
    uint32_t halfBits = 2u * (1u + dataBits); // start bit + data bits
    if (data->inputControl.bits.parityGeneration)
    {
        halfBits += 2u;
    }
    if (data->inputControl.bits.stopBits)
    {
        halfBits += 2u;
    }
    else
    {
        halfBits += (dataBits == 5u) ? 3u : 4u;
    }

    double mhz = cpu_throttle_get_mhz();
    double ticks = ((double)halfBits / 2.0) * mhz * 1000000.0 / s_terminal_baud;
    if (ticks < 1.0)
    {
        return 1;
    }
    return (uint32_t)(ticks + 0.5);
}

// Character input handler for terminal devices
static void terminal_input_function(Device *device, char c)
{
    if (!device)
    {
        return;
    }
    terminal_queue_key_code(device, (uint8_t)c);
}


Device *terminal_create_device(uint8_t thumbwheel)
{
    Device *dev = malloc(sizeof(Device));
    if (!dev)
    {
        return NULL;
    }

    TerminalData *data = malloc(sizeof(TerminalData));
    if (!data)
    {
        free(dev);
        return NULL;
    }

    // Initialize device base structure as a character device
    dev_init(dev, thumbwheel, DEVICE_CLASS_CHARACTER, 0);

    // Set up device-specific data
    memset(data, 0, sizeof(TerminalData));

    // Find device definition
    const DeviceDefinition *def = NULL;
    if (thumbwheel < num_device_definitions)
    {
        if (thumbwheel > 0)
        {
            thumbwheel--; // Offset into definitions is 0
        }
        def = &device_definitions[thumbwheel];
    }
    else
    {
        LOG(LOG_CAT_TERM, LOG_WARN, "Unexpected thumbwheel code %d\n", thumbwheel);
        free(data);
        free(dev);
        return NULL;
    }

    // Set up device properties
    dev->identCode = def->identCode;
    dev->startAddress = def->addressBase;
    dev->logicalDevice = def->logicalDevice;
    dev->endAddress = def->addressBase + 7;
    dev->interruptLevel = 10; // 10 = output, 12 = input
    snprintf(dev->memoryName, sizeof(dev->memoryName), "%s", def->deviceName);

    // Set up device function pointers
    dev->Reset = terminal_reset;
    dev->Tick = terminal_tick;
    dev->TickNeeded = terminal_tick_needed;
    dev->Read = terminal_read;
    dev->Write = terminal_write;
    dev->Ident = terminal_ident;
    dev->deviceData = data;

    // Initialize input queue
    data->inputQueue.head = 0;
    data->inputQueue.tail = 0;
    data->inputQueue.count = 0;

    // Ready to be written to
    data->outputStatus.bits.readyForTransfer = true;


    // hook up  Device_SetCharacterInput to Terminal_QueueKeyCode
    dev_set_character_input(dev, terminal_input_function);

    LOG(LOG_CAT_TERM, LOG_INFO, "Terminal %d created (%s, ident %o, address %o)\n",
        dev->logicalDevice, dev->memoryName, dev->identCode, dev->startAddress);
    return dev;
}
