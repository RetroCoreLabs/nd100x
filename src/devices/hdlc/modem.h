/*
 * modem.h - HDLC modem: TCP link state, control lines and byte queues.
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

#ifndef MODEM_H
#define MODEM_H

#include <stdint.h>
#include <stdbool.h>

// Networking is available on every native target - POSIX directly, Windows
// via the net_compat.h shim over Winsock2. Only WASM is stubbed out (no
// sockets / threads in the browser).
#if !defined(__EMSCRIPTEN__)
#define MODEM_HAS_NETWORKING 1
#include <pthread.h>   /* libpthread on POSIX, winpthreads on MinGW */
#include <stdatomic.h> /* C11 atomics - works on both toolchains */
#endif

typedef struct Device Device;

// Thread-safe byte queue for RX/TX between worker thread and emulation
// Must be large enough to absorb TCP bursts without dropping bytes,
// which would break HDLC frame boundaries and cause CRC errors.
#define MODEM_QUEUE_SIZE (512 * 1024)

#ifdef MODEM_HAS_NETWORKING
// clang-format off
typedef struct {
    uint8_t buf[MODEM_QUEUE_SIZE];
    atomic_int head;    // written by producer, with mtx held
    atomic_int tail;    // written by consumer, with mtx held
    pthread_mutex_t mtx;
} ModemQueue;
// clang-format on
#endif

// Modem signal callback function types
typedef void (*ModemDataCallback)(Device *device, const uint8_t *data, int length);
typedef void (*ModemSignalCallback)(Device *device, bool pin_value);

// Modem state structure
// clang-format off
typedef struct ModemState {
    // Modem signal states (read by emulation, set by callbacks)
    bool ringIndicator;
    bool dataSetReady;
    bool signalDetector;
    bool clearToSend;
    bool requestToSend;
    bool dataTerminalReady;

    // Config (set once at startup, read-only after)
    bool isServer;
    bool isSerial;      // true = host serial port; address holds the device name
    char address[256];  // TCP host (client mode) or serial device (serial mode)
    int port;
    int baud;           // serial line speed (serial mode only)

#ifdef MODEM_HAS_NETWORKING
    // Shared state between worker thread and emulation
    atomic_bool connected;      // true when TCP link is up
    atomic_bool networkStarted; // true after StartModem called
    atomic_bool shutdownReq;    // signal worker to exit

    // Thread-safe queues
    ModemQueue rxQueue;         // worker writes, Tick reads
    ModemQueue txQueue;         // SendBytes writes, worker reads

    // Worker thread handle
    pthread_t workerThread;
    bool workerRunning;
#else
    /* No atomics on non-networking platforms - single-threaded access */
    bool connected;
    bool networkStarted;
    #ifndef atomic_store
    #define atomic_store(ptr, val) (*(ptr) = (val))
    #endif
    #ifndef atomic_load
    #define atomic_load(ptr) (*(ptr))
    #endif
#endif

#if defined(__EMSCRIPTEN__)
    /** Gateway WebSocket channel index 0-3 (thumbwheel - 1); used for TX to JS. */
    int wasmBridgeChannel;
#endif

    // Traffic statistics
    uint64_t bytesTx;
    uint64_t bytesRx;
    uint64_t rxDropped;     // bytes dropped due to rxQueue overflow
    uint64_t txDropped;     // bytes dropped due to txQueue overflow

    // Callbacks to HDLC device (called from emulation thread only)
    Device *hdlcDevice;
    ModemDataCallback onReceivedData;
    ModemSignalCallback onRingIndicator;
    ModemSignalCallback onDataSetReady;
    ModemSignalCallback onSignalDetector;
    ModemSignalCallback onClearToSend;
    ModemSignalCallback onRequestToSend;
    ModemSignalCallback onDataTerminalReady;

} ModemState;
// clang-format on

/**
 * @brief Zero the modem state, store the owning HDLC device and, when
 *        networking is compiled in, init the network subsystem and the
 *        RX/TX byte queues.
 * @param modem Modem state to initialize.
 * @param hdlcDevice Owning HDLC device, passed back to callbacks.
 * @return void.
 */
void modem_init(ModemState *modem, Device *hdlc_device);

/**
 * @brief Signal the worker thread to shut down, join it, and (when
 *        networking is compiled in) destroy the RX/TX queues and shut down
 *        the network subsystem.
 * @param modem Modem state to destroy.
 * @return void.
 */
void modem_destroy(ModemState *modem);

/**
 * @brief Store the server/client role, address and port, then start the TCP
 * worker thread (or the WASM gateway bridge) that carries the modem link.
 * @param modem Modem state to configure and start.
 * @param isServer true to listen for a connection, false to connect out.
 * @param address Remote address to connect to (client mode); unverified for
 *        server mode.
 * @param port TCP port to listen on or connect to.
 * @return void.
 */
void modem_start(ModemState *modem, bool is_server, const char *address, int port);

/**
 * @brief Store a serial device and line speed, then start the worker thread
 *        that opens the host serial port and moves bytes between it and the
 *        modem queues, unchanged in both directions. If the port cannot be
 *        opened, or disappears later (USB unplug), the worker logs it and
 *        tries to open it again every 2 seconds. The browser build has no
 *        serial port: there this only logs an error.
 * @param modem Modem state to configure and start.
 * @param device Serial device: "/dev/ttyACM0" on POSIX, "COM18" on Windows.
 * @param baud Line speed; see hdlc_link_spec_is_valid_baud().
 * @return void.
 */
void modem_start_serial(ModemState *modem, const char *device, int baud);

/**
 * @brief Called once per CPU loop iteration: drain any bytes the worker
 *        thread queued from the network into the HDLC receiver callback.
 *        Never touches a socket directly.
 * @param modem Modem state to service.
 * @return void.
 */
void modem_tick(ModemState *modem);

/**
 * @brief Set the Data Terminal Ready line and, since this modem model loops
 *        DTR back to DSR, also update Data Set Ready and fire the DTR
 *        callback on change.
 * @param modem Modem state to update.
 * @param value New DTR level.
 * @return void.
 */
void modem_set_dtr(ModemState *modem, bool value);

/**
 * @brief Set the Request To Send line and, since this modem model loops RTS
 *        back to CTS, also update Clear To Send and fire the RTS callback on
 *        change.
 * @param modem Modem state to update.
 * @param value New RTS level.
 * @return void.
 */
void modem_set_rts(ModemState *modem, bool value);

/**
 * @brief Set the Data Set Ready line and fire the DSR callback on change.
 * @param modem Modem state to update.
 * @param value New DSR level.
 * @return void.
 */
void modem_set_dsr(ModemState *modem, bool value);

/**
 * @brief Set the Clear To Send line and fire the CTS callback on change.
 * @param modem Modem state to update.
 * @param value New CTS level.
 * @return void.
 */
void modem_set_cts(ModemState *modem, bool value);

/**
 * @brief Enqueue one byte for transmission over the TCP link (or WASM
 *        gateway bridge); the byte is dropped if the link is not connected.
 * @param modem Modem state to send through.
 * @param data Byte to transmit.
 * @return void.
 */
void modem_send_byte(ModemState *modem, uint8_t data);

/**
 * @brief Enqueue a block of bytes for transmission over the TCP link (or
 *        WASM gateway bridge); the block is dropped if the link is not
 *        connected.
 * @param modem Modem state to send through.
 * @param data Bytes to transmit.
 * @param length Number of bytes in data.
 * @return void.
 */
void modem_send_bytes(ModemState *modem, const uint8_t *data, int length);

/**
 * @brief Register the callback invoked with bytes drained from the RX queue
 *        by Modem_Tick.
 * @param modem Modem state to update.
 * @param callback Function to call with received data.
 * @return void.
 */
void modem_set_received_data_callback(ModemState *modem, ModemDataCallback callback);

/**
 * @brief Register the callback invoked when the Ring Indicator line changes.
 * @param modem Modem state to update.
 * @param callback Function to call with the new signal level.
 * @return void.
 */
void modem_set_ring_indicator_callback(ModemState *modem, ModemSignalCallback callback);

/**
 * @brief Register the callback invoked when the Data Set Ready line changes.
 * @param modem Modem state to update.
 * @param callback Function to call with the new signal level.
 * @return void.
 */
void modem_set_data_set_ready_callback(ModemState *modem, ModemSignalCallback callback);

/**
 * @brief Register the callback invoked when the Signal Detector line
 *        changes.
 * @param modem Modem state to update.
 * @param callback Function to call with the new signal level.
 * @return void.
 */
void modem_set_signal_detector_callback(ModemState *modem, ModemSignalCallback callback);

/**
 * @brief Register the callback invoked when the Clear To Send line changes.
 * @param modem Modem state to update.
 * @param callback Function to call with the new signal level.
 * @return void.
 */
void modem_set_clear_to_send_callback(ModemState *modem, ModemSignalCallback callback);

/**
 * @brief Register the callback invoked when the Request To Send line
 *        changes.
 * @param modem Modem state to update.
 * @param callback Function to call with the new signal level.
 * @return void.
 */
void modem_set_request_to_send_callback(ModemState *modem, ModemSignalCallback callback);

/**
 * @brief Register the callback invoked when the Data Terminal Ready line
 *        changes.
 * @param modem Modem state to update.
 * @param callback Function to call with the new signal level.
 * @return void.
 */
void modem_set_data_terminal_ready_callback(ModemState *modem, ModemSignalCallback callback);

/**
 * @brief Report the line inputs the modem holds now, as stored in its state.
 *
 * Only reads the stored levels; it calls no callback and changes nothing. The
 * card uses it after its own reset to show the line's present state again.
 *
 * @param modem Modem to read; NULL gives all four as false.
 * @param signal_detector Out: signal detect (carrier) level.
 * @param data_set_ready Out: data set ready level.
 * @param ring_indicator Out: ring indicator level.
 * @param clear_to_send Out: clear to send (ready for sending) level.
 * @return void.
 */
void modem_get_line_inputs(const ModemState *modem, bool *signal_detector, bool *data_set_ready,
                           bool *ring_indicator, bool *clear_to_send);

#if defined(__EMSCRIPTEN__)
void modem_set_wasm_bridge_channel(ModemState *modem, int channel);
void modem_start_wasm_bridge(ModemState *modem);
void modem_set_carrier_present(ModemState *modem, bool present);
#endif

#endif // MODEM_H
