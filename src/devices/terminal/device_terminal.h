/*
 * device_terminal.h - Terminal device: registers, status bits and input buffer.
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


#ifndef DEVICE_TERMINAL_H
#define DEVICE_TERMINAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../devices_types.h"

/* Keys waiting on the HOST side of the line: typed, pasted, or sent through --pipe or telnet,
 * and not yet carried to the UART. The UART itself holds one character (uartInputBuf). */
#define TERMINAL_QUEUE_SIZE 256

/* Line speed when nothing else sets it: 9600 baud, speed switch setting 7 (ND-06.016.01,
 * Appendix C.1.2 for the console on the CPU module, C.2.3 for the 3010 terminal module). */
#define TERMINAL_DEFAULT_BAUD 9600.0


// Circular buffer structure for input queue
typedef struct
{
    uint8_t buffer[TERMINAL_QUEUE_SIZE];
    size_t head;
    size_t tail;
    /* Keys are put in on one host thread (the telnet client thread, the DAP thread, the main
     * loop) and taken off on the CPU's. tail is moved only by the side that puts in, head only by
     * the side that takes off; count is moved by both, so every ++ and -- on it is one atomic
     * step (an _Atomic object's ++/-- is, C11 6.5.2.4). As a plain volatile size_t one thread's
     * ++ and the other's -- could lose one of the two: a key left in the buffer that the count
     * did not cover, or a slot counted that was never written (test terminal_queue_threads). */
    _Atomic size_t count;
} CircularBuffer;

// Terminal registers
// clang-format off
typedef enum {
    TERMINAL_READ_INPUT_DATA = 0,      // 300: Read input data
    TERMINAL_WRITE_NO_OPERATION = 1,   // 301: No operation
    TERMINAL_READ_INPUT_STATUS = 2,    // 302: Read input status
    TERMINAL_WRITE_INPUT_CONTROL = 3,  // 303: Set input control
    TERMINAL_READ_RETURN0 = 4,         // 304: Returns 0 in the A register and has no other effect.
    TERMINAL_WRITE_DATA = 5,           // 305: Write data (according to input control word setting).
    TERMINAL_READ_OUTPUT_STATUS = 6,   // 306: Read output status.
    TERMINAL_WRITE_SET_OUTPUT_CONTROL = 7 // 307: Set output control
} TerminalRegister;
// clang-format on

// Input status register bits
// IOX 302: Read input status.
// clang-format off
typedef union {
    uint16_t raw;
    struct {
        uint16_t interruptEnabled : 1;         // Bit 0: Data available will give interrupt
        uint16_t reserved1 : 1;                // Bit 1: Not used
        uint16_t deviceActivated : 1;          // Bit 2: Device is activated
        uint16_t deviceReadyForTransfer : 1;   // Bit 3: Data is available
        uint16_t errorOr : 1;                  // Bit 4: Inclusive or of error bits 5-7
        uint16_t framingError : 1;             // Bit 5: Framing error
        uint16_t parityError : 1;              // Bit 6: Parity error
        uint16_t overrunError : 1;             // Bit 7: Overrun
        uint16_t reserved2 : 3;                // Bits 8-10: Not used
        uint16_t carrierMissing : 1;           // Bit 11: Carrier missing
        uint16_t reserved3 : 4;                // Bits 12-15: Not used
        //Bits 1-2 and 8-15 are always zero.
    } bits;
} InputStatusRegister;
// clang-format on

// Input control register bits
// IOX 303: Set input control.
// clang-format off
typedef union {
    uint16_t raw;
    struct {
        uint16_t interruptEnabled : 1;     // Bit 0: Enable interrupt if data available
        uint16_t reserved1 : 1;            // Bit 1: Not used
        uint16_t deviceActivated : 1;      // Bit 2: Device is activated
        uint16_t testMode : 1;             // Bit 3: Test mode
        uint16_t deviceClear : 1;          // Bit 4: Device clear
        uint16_t reserved2 : 6;            // Bits 5-10: Not used
        uint16_t characterLength : 2;      // Bits 11-12: Character length (0=8, 1=7, 2=6, 3=5)
        uint16_t stopBits : 1;             // Bit 13: Stop bits (0=2 bits, 1=1 bit)
        uint16_t parityGeneration : 1;     // Bit 14: Parity generation (If this control bit is 0, no parity will bit will be added to the character on the output channel and the received character will not be checked for parity. A 1 in this control bit will add an even parity bit to the character on the output channel, and give an error indication if the received character has an odd parity.)
        uint16_t reserved3 : 1;            // Bit 15: Not used
    } bits;
} InputControlRegister;
// clang-format on

// Output status register bits
// clang-format off
typedef union {
    uint16_t raw;
    struct {
        uint16_t interruptEnabled : 1;     // Bit 0: Ready for transfer will give interrupt
        uint16_t reserved1 : 2;            // Bits 1-2: Not used
        uint16_t readyForTransfer : 1;     // Bit 3: Ready for transfer
        uint16_t reserved2 : 2;            // Bits 4-5: Not used
        uint16_t reserved3 : 5;            // Bits 6-10: Not used
        uint16_t carrierMissing : 1;       // Bit 11: Carrier missing, "as for input channel" (ND-06.016.01 B.2.2, output status)
        uint16_t reserved4 : 4;            // Bits 12-15: Not used
    } bits;
} OutputStatusRegister;
// clang-format on

// Output control register bits
// clang-format off
typedef union {
    uint16_t raw;
    struct {
        uint16_t interruptEnabled : 1;     // Bit 0: Enable interrupt if ready for transfer
        uint16_t reserved : 15;            // Bits 1-15: Not used
    } bits;
} OutputControlRegister;
// clang-format on

// Device definition structure
typedef struct
{
    uint16_t addressBase;
    uint16_t identCode;
    uint16_t logicalDevice;
    const char *deviceName;
} DeviceDefinition;

// Terminal device data structure
typedef struct
{
    /*
    bool active;
    bool inputReadyForTransfer;

    bool inputInterruptEnabled;
    bool testMode;
    bool parityGeneration;
    */

    bool noCarrier;
    // UART input buffer
    uint16_t uartInputBuf;

    /* The key at the head of the input queue is on the wire: lineTicksLeft instructions are
     * left before its last stop bit is in (terminal_tick). lineTimed is false until the head
     * key's time has been set. Both are written on the CPU thread only. */
    uint32_t lineTicksLeft;
    bool lineTimed;

    // Add input queue
    CircularBuffer inputQueue;

    InputStatusRegister inputStatus;
    InputControlRegister inputControl;
    OutputStatusRegister outputStatus;
    OutputControlRegister outputControl;

    /* Called when a byte has landed in the input data register (input status bit 3, the moment
     * the card asks for its level-12 interrupt). NULL: nobody listens. */
    void (*inputListener)(Device *self, void *context);
    void *inputListenerContext;
} TerminalData;

/**
 * @brief The listener called when a byte lands in the input data register, at the moment the
 *        card asks for its input interrupt. nd100x's shell has no SINTRAN driver to answer that
 *        interrupt and takes the byte in the listener instead, at the same moment.
 * @param self The terminal device. @param fn The listener, NULL for none. @param context Its context.
 */
void terminal_set_input_listener(Device *self, void (*fn)(Device *self, void *context), void *context);

// Function declarations
/**
 * @brief Create and initialize the console terminal character device.
 * @param thumbwheel Card thumbwheel; selects the IOX address block.
 * @return The new Device, or NULL on allocation failure.
 */
Device *terminal_create_device(uint8_t thumbwheel);

/**
 * @brief Append a keycode to the terminal's input queue, or set the overrun
 *        error bit if the queue is full.
 * @param self The terminal device.
 * @param keycode The keycode to queue.
 */
void terminal_queue_key_code(Device *self, uint8_t keycode);
void terminal_set_carrier(Device *self, bool missing);

/**
 * @brief Free places in the terminal's input queue. A reader of keys (keyboard, --pipe,
 *        telnet) takes no more from its source than this, so a long paste waits at the
 *        source instead of overflowing the queue, as a real terminal waits for the line.
 * @param self The terminal device (NULL gives 0).
 * @return Number of keys the queue can take now.
 */
size_t terminal_input_room(Device *self);

/**
 * @brief Take the oldest key waiting in the terminal's input queue, without its line time.
 *        For nd100x's shell, which reads its command line from the keys typed ahead while a
 *        program ran. The byte the card already holds (IOX 300) is older than these.
 * @param self The terminal device.
 * @return The key, or -1 when none waits.
 */
int terminal_take_queued_key(Device *self);

/**
 * @brief Console input trace. With the environment variable ND100X_INPUT_TRACE set to a file
 *        name, every console byte is written there at each step it passes, one line each:
 *        "<step> <device address, octal> <byte, octal>". Steps: K read from the keyboard or
 *        --pipe, Q put in a terminal's input queue, O dropped because that queue was full,
 *        D handed to the debugger (the CPU was stopped), X dropped because no terminal took
 *        input, C taken by the CPU from the queue, W written by the CPU to the terminal
 *        (the whole byte, before bit 7 is taken off for the screen), R read by the CPU from
 *        the input data register (IOX 300; the value as read, 0 when no character was ready),
 *        I written by the CPU to the input control register (IOX 303; the whole 16-bit word,
 *        six octal digits). Without the variable nothing is written.
 *        Why: BUGS.md D5 - text sent to the console was sometimes never echoed, and nothing
 *        showed where it stopped.
 * @param step One of K Q O D X C W R I.
 * @param self The terminal device, or NULL when there is none (K, D, X).
 * @param value The byte, or for I the control word.
 */
void terminal_input_trace(char step, const Device *self, uint16_t value);

/**
 * @brief Set the line speed of every terminal: the speed switch on the card. The
 *        ND-100 speed switch offers 50 to 9600 baud (ND-06.016.01 Appendix C.1.2, C.2.3).
 * @param baud Bits per second; values <= 0 are ignored.
 */
void terminal_set_baud(double baud);

/**
 * @brief The line speed set with terminal_set_baud (TERMINAL_DEFAULT_BAUD if never set).
 */
double terminal_get_baud(void);

/**
 * @brief Instructions one character takes on the input line: start bit, data bits, parity
 *        bit and stop bits as the input control word sets them (IOX 303 bits 11-14), at the
 *        line speed, counted at the emulator's real-time instruction rate
 *        (cpu_throttle_get_mhz, the same rate the 20 ms clock is built on).
 * @param self The terminal device.
 * @return Instructions per character, at least 1.
 */
uint32_t terminal_char_ticks(Device *self);
#endif // DEVICE_TERMINAL_H
