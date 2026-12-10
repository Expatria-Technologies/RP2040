/*
  i2c_stream.c - I2C stream plugin, grblHAL as I2C host talking to an I2C device
                 (e.g. a pendant bridge) that raises the I2C strobe (KPSTR)
                 when it has data to be read.

  Part of grblHAL

  grblHAL is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  grblHAL is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with grblHAL. If not, see <http://www.gnu.org/licenses/>.

  Wire protocol (all transfers are at most 32 bytes):

  Device -> host: the device holds the strobe low while it has data waiting.
    The host reads exactly 32 bytes: [hdr][31 data]
      hdr bits 0-5: COUNT of valid data bytes (0-31)
      hdr bit 6:    HALT asserted on the device (informational)
      hdr bit 7:    MORE, further data is waiting after this frame
  Host -> device: the host writes [COUNT][data...], COUNT 1-31.

  The stream registers as the MPG stream with realtime character switching
  (CMD_MPG_MODE_TOGGLE, 0x8B), so the device can take control on demand.

  All I2C traffic happens in the foreground (on_execute_realtime and
  on_execute_delay), never in the strobe interrupt.
*/

#include "driver.h"

#if I2C_STREAM_ENABLE

#if !I2C_STROBE_ENABLE
#error "I2C stream requires I2C_STROBE_ENABLE, the device signals pending data on the I2C strobe (KPSTR)!"
#endif

#include <string.h>

#include "grbl/hal.h"
#include "grbl/task.h"
#include "grbl/report.h"
#include "grbl/protocol.h"
#include "grbl/state_machine.h"

#ifndef I2C_STREAM_ADDRESS
#define I2C_STREAM_ADDRESS 0x4A
#endif

#define I2C_STREAM_FRAME_SIZE       32
#define I2C_STREAM_MAX_DATA         (I2C_STREAM_FRAME_SIZE - 1)
#define I2C_STREAM_HDR_COUNT        0x3F
#define I2C_STREAM_HDR_HALT         0x40
#define I2C_STREAM_HDR_MORE         0x80

#define I2C_STREAM_MAX_FRAMES_POLL  2       // read/write at most this many frames per poll (~3 ms each at 100 kHz)
#define I2C_STREAM_REREAD_MS        10      // re-read interval while the strobe stays asserted
#define I2C_STREAM_TX_TIMEOUT_MS    500     // drop output after this long without a successful write

static stream_rx_buffer_t rxbuf = {0};
static stream_tx_buffer_t txbuf = {0};

static volatile bool strobe_asserted = false;
static volatile bool read_requested = false;
static bool rx_disabled = false, more_pending = false, connected = false, busy = false;
static uint32_t last_read = 0, last_tx_ok = 0;

static enqueue_realtime_command_ptr enqueue_realtime_command = protocol_enqueue_realtime_command;
static on_execute_realtime_ptr on_execute_realtime, on_execute_delay;
static on_report_options_ptr on_report_options;

// ---- Receive (device -> host) ----

static uint16_t i2cRxCount (void)
{
    uint_fast16_t head = rxbuf.head, tail = rxbuf.tail;

    return BUFCOUNT(head, tail, RX_BUFFER_SIZE);
}

static uint16_t i2cRxFree (void)
{
    return (RX_BUFFER_SIZE - 1) - i2cRxCount();
}

static int32_t i2cGetC (void)
{
    uint_fast16_t tail = rxbuf.tail;

    if(tail == rxbuf.head)
        return SERIAL_NO_DATA;

    int32_t data = (int32_t)rxbuf.data[tail];
    rxbuf.tail = BUFNEXT(tail, rxbuf);

    return data;
}

static void i2cRxFlush (void)
{
    rxbuf.tail = rxbuf.head;
    rxbuf.overflow = false;
}

static void i2cRxCancel (void)
{
    rxbuf.overflow = false;
    rxbuf.tail = rxbuf.head;
    rxbuf.data[rxbuf.head] = ASCII_CAN;
    rxbuf.head = BUFNEXT(rxbuf.head, rxbuf);
}

static bool i2cSuspendInput (bool suspend)
{
    return stream_rx_suspend(&rxbuf, suspend);
}

static bool i2cDisableRx (bool disable)
{
    rx_disabled = disable;

    return true;
}

static bool i2cEnqueueRtCommand (uint8_t c)
{
    return enqueue_realtime_command(c);
}

static enqueue_realtime_command_ptr i2cSetRtHandler (enqueue_realtime_command_ptr handler)
{
    enqueue_realtime_command_ptr prev = enqueue_realtime_command;

    if(handler)
        enqueue_realtime_command = handler;

    return prev;
}

static void rx_add (uint8_t c)
{
    if(!enqueue_realtime_command(c)) {
        uint_fast16_t next_head = BUFNEXT(rxbuf.head, rxbuf);
        if(next_head == rxbuf.tail)
            rxbuf.overflow = true;
        else {
            rxbuf.data[rxbuf.head] = c;
            rxbuf.head = next_head;
        }
    }
}

// Read one frame, returns false on bus error.
static bool read_frame (void)
{
    uint8_t frame[I2C_STREAM_FRAME_SIZE];

    if(!i2c_receive(I2C_STREAM_ADDRESS, frame, sizeof(frame), true)) {
        connected = false;
        more_pending = false;
        return false;
    }

    connected = true;
    last_read = hal.get_elapsed_ticks();

    uint_fast8_t count = frame[0] & I2C_STREAM_HDR_COUNT, idx;

    if(count > I2C_STREAM_MAX_DATA)
        count = I2C_STREAM_MAX_DATA;

    for(idx = 1; idx <= count; idx++)
        rx_add(frame[idx]);

    more_pending = !!(frame[0] & I2C_STREAM_HDR_MORE) && count > 0;

    return true;
}

// ---- Transmit (host -> device) ----

static uint16_t i2cTxCount (void)
{
    uint_fast16_t head = txbuf.head, tail = txbuf.tail;

    return BUFCOUNT(head, tail, TX_BUFFER_SIZE);
}

static void i2cTxFlush (void)
{
    txbuf.tail = txbuf.head;
}

static void i2c_stream_poll (void);

static bool i2cPutC (const uint8_t c)
{
    uint_fast16_t next_head = BUFNEXT(txbuf.head, txbuf);

    while(txbuf.tail == next_head) {        // Buffer full, block until space is available...
        if(!connected)                      // ...unless nobody is listening.
            return false;
        if(busy)                            // Called from within the poll, cannot flush.
            return false;
        i2c_stream_poll();
        if(txbuf.tail == next_head && !hal.stream_blocking_callback())
            return false;
    }

    txbuf.data[txbuf.head] = c;
    txbuf.head = next_head;

    return true;
}

static void i2cWriteS (const char *s)
{
    uint8_t c, *ptr = (uint8_t *)s;

    while((c = *ptr++) != '\0')
        i2cPutC(c);
}

static void i2cWrite (const uint8_t *s, uint16_t length)
{
    uint8_t *ptr = (uint8_t *)s;

    while(length--)
        i2cPutC(*ptr++);
}

// Write one frame of pending output, returns false on bus error.
static bool write_frame (void)
{
    uint8_t frame[I2C_STREAM_FRAME_SIZE];
    uint_fast16_t tail = txbuf.tail;
    uint_fast8_t count = 0;

    while(count < I2C_STREAM_MAX_DATA && tail != txbuf.head) {
        frame[++count] = txbuf.data[tail];
        tail = BUFNEXT(tail, txbuf);
    }

    if(count == 0)
        return true;

    frame[0] = count;

    if(!i2c_send(I2C_STREAM_ADDRESS, frame, count + 1, true)) {
        // Device busy (NACK) or absent: keep the data and retry later,
        // unless it has not accepted anything for a while.
        if(hal.get_elapsed_ticks() - last_tx_ok > I2C_STREAM_TX_TIMEOUT_MS) {
            txbuf.tail = txbuf.head;
            connected = false;
        }
        return false;
    }

    txbuf.tail = tail;
    last_tx_ok = hal.get_elapsed_ticks();
    connected = true;

    return true;
}

// ---- Foreground poll ----

static void i2c_stream_poll (void)
{
    if(busy)
        return;

    busy = true;

    uint_fast8_t frames = I2C_STREAM_MAX_FRAMES_POLL;

    // Output first so responses are not held up by incoming data.
    if(txbuf.tail == txbuf.head)
        last_tx_ok = hal.get_elapsed_ticks();
    else while(frames && txbuf.tail != txbuf.head && write_frame())
        frames--;

    if(!rx_disabled) {

        frames = I2C_STREAM_MAX_FRAMES_POLL;

        bool reread = strobe_asserted && (hal.get_elapsed_ticks() - last_read >= I2C_STREAM_REREAD_MS);

        // Leave data in the device (strobe stays asserted) when there is no room for a full frame.
        while(frames-- && (read_requested || more_pending || reread) && i2cRxFree() >= I2C_STREAM_MAX_DATA) {
            read_requested = false;
            reread = false;
            if(!read_frame())
                break;
        }
    }

    busy = false;
}

static void onExecuteRealtime (sys_state_t state)
{
    on_execute_realtime(state);

    i2c_stream_poll();
}

static void onExecuteDelay (sys_state_t state)
{
    on_execute_delay(state);

    i2c_stream_poll();
}

static void read_task (void *data)
{
    i2c_stream_poll();
}

ISR_CODE static bool ISR_FUNC(i2c_strobe_handler)(uint_fast8_t id, bool asserted)
{
    if((strobe_asserted = asserted)) {
        read_requested = true;
        task_add_immediate(read_task, NULL);
    }

    return true;
}

static bool i2cIsConnected (void)
{
    return connected;
}

static void onReportOptions (bool newopt)
{
    on_report_options(newopt);

    if(!newopt)
        report_plugin("I2C stream", "0.01");
}

bool i2c_stream_init (void)
{
    static const io_stream_t stream = {
        .type = StreamType_I2C,
        .instance = 0,
        .is_connected = i2cIsConnected,
        .read = i2cGetC,
        .write = i2cWriteS,
        .write_n = i2cWrite,
        .write_char = i2cPutC,
        .enqueue_rt_command = i2cEnqueueRtCommand,
        .get_rx_buffer_free = i2cRxFree,
        .get_rx_buffer_count = i2cRxCount,
        .get_tx_buffer_count = i2cTxCount,
        .reset_read_buffer = i2cRxFlush,
        .cancel_read_buffer = i2cRxCancel,
        .reset_write_buffer = i2cTxFlush,
        .suspend_read = i2cSuspendInput,
        .disable_rx = i2cDisableRx,
        .set_enqueue_rt_handler = i2cSetRtHandler
    };

    if(!(i2c_start().ok && hal.irq_claim && hal.irq_claim(IRQ_I2C_Strobe, 0, i2c_strobe_handler)))
        return false;

    // The device may be powered later (pendant bridge), so register even if it does not answer now.
    connected = i2c_probe(I2C_STREAM_ADDRESS);
    last_tx_ok = last_read = hal.get_elapsed_ticks();

    on_execute_realtime = grbl.on_execute_realtime;
    grbl.on_execute_realtime = onExecuteRealtime;

    on_execute_delay = grbl.on_execute_delay;
    grbl.on_execute_delay = onExecuteDelay;

    on_report_options = grbl.on_report_options;
    grbl.on_report_options = onReportOptions;

    hal.driver_cap.mpg_mode = stream_mpg_register(&stream, false, stream_mpg_check_enable);

    // Data may already be waiting.
    read_requested = true;

    return hal.driver_cap.mpg_mode;
}

#endif // I2C_STREAM_ENABLE
