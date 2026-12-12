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

  There is no polling. Reads are driven by the strobe: its falling edge
  schedules a foreground read, and reading continues frame by frame while
  the device keeps the strobe asserted (or flags MORE). Writes are
  scheduled when output is queued. No I2C traffic runs in the interrupt.
*/

#include "driver.h"

#if I2C_STREAM_ENABLE

#if !I2C_STROBE_ENABLE
#error "I2C stream requires I2C_STROBE_ENABLE, the device signals pending data on the I2C strobe (KPSTR)!"
#endif

#include <string.h>

#include "i2c.h"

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

#define I2C_STREAM_NACK_RETRY_MS    2       // retry a write the device NACKed (its receive buffer was full)
#define I2C_STREAM_TX_TIMEOUT_MS    500     // drop output after this long without a successful write
#define I2C_STREAM_RD_RETRY_MS      5       // retry a failed read while the strobe is still asserted

static stream_rx_buffer_t rxbuf = {0};
static stream_tx_buffer_t txbuf = {0};

static volatile bool strobe_asserted = false;
static volatile bool read_scheduled = false;
static bool rx_disabled = false, rx_blocked = false, write_scheduled = false, connected = false, busy = false;
static uint32_t last_tx_ok = 0;

// Diagnostics, shown by $I.
static struct {
    uint32_t strobes, frames_rd, bytes_rd, rd_errors, frames_wr, bytes_wr, wr_nacks, wr_drops;
    int rd_last_err, wr_last_err;
} stats = {0};

static enqueue_realtime_command_ptr enqueue_realtime_command = protocol_enqueue_realtime_command;
static on_report_options_ptr on_report_options;

static void read_task (void *data);
static void i2cWriteS (const char *s);
static void write_task (void *data);

static void schedule_read (void)
{
    if(!read_scheduled) {
        read_scheduled = true;
        task_add_immediate(read_task, NULL);
    }
}

static void schedule_write (void)
{
    if(!write_scheduled) {
        write_scheduled = true;
        task_add_immediate(write_task, NULL);
    }
}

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

    // A read was held back for lack of room and the device is still waiting.
    if(rx_blocked && strobe_asserted && i2cRxFree() >= I2C_STREAM_MAX_DATA) {
        rx_blocked = false;
        schedule_read();
    }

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
    if((rx_disabled = disable) == false && strobe_asserted)
        schedule_read();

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

static void rx_put (uint8_t c)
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

// ---- Jog lines outside MPG mode ----
//
// Outside MPG mode core refuses $J= from the MPG stream (error 78, $J is not allow_redirect).
// Jog lines are caught here and queued with grbl.enqueue_gcode(), the same way the keypad
// plugin jogs: core runs them at a safe point, only when Idle, Jogging or in Alarm.
// Everything else is passed on unchanged, realtime characters immediately.

static struct {
    enum { Line_Start = 0, Line_Prefix, Line_Pass, Line_Jog } state;
    uint_fast16_t len;
    char data[LINE_BUFFER_SIZE];
} jog = {0};

static inline bool is_realtime (uint8_t c)
{
    return c >= 0x80 || c < ' ' || c == CMD_STATUS_REPORT_LEGACY || c == CMD_CYCLE_START_LEGACY || c == CMD_FEED_HOLD_LEGACY;
}

static void jog_submit (void)
{
    jog.data[jog.len] = '\0';
    jog.data[1] = 'J';

    if(jog.len >= sizeof(jog.data) - 1) {
        i2cWriteS("error:");
        i2cWriteS(uitoa(Status_Overflow));
        i2cWriteS(ASCII_EOL);
    } else if(grbl.enqueue_gcode(jog.data))
        i2cWriteS("ok" ASCII_EOL);
    else {
        i2cWriteS("error:");
        i2cWriteS(uitoa(Status_IdleError));
        i2cWriteS(ASCII_EOL);
    }
}

static void rx_add (uint8_t c)
{
    if(sys.mpg_mode) {                      // Primary input: core handles $J= itself.
        jog.state = Line_Start;
        jog.len = 0;
        rx_put(c);
        return;
    }

    if(c == ASCII_CR || c == ASCII_LF) {
        if(jog.state == Line_Jog)
            jog_submit();
        else {
            if(jog.state == Line_Prefix)    // An unfinished "$J" prefix, pass it on.
                for(uint_fast16_t idx = 0; idx < jog.len; idx++)
                    rx_put(jog.data[idx]);
            rx_put(c);
        }
        jog.state = Line_Start;
        jog.len = 0;
        return;
    }

    if(jog.state == Line_Pass || is_realtime(c)) {
        rx_put(c);
        return;
    }

    if(jog.state == Line_Jog) {
        if(jog.len < sizeof(jog.data) - 1)
            jog.data[jog.len++] = c;
        return;
    }

    // Line_Start or Line_Prefix: match "$J=" (J in either case).
    static const char prefix[] = "$J=";

    jog.data[jog.len++] = c;

    if(CAPS(c) == prefix[jog.len - 1])
        jog.state = jog.len == 3 ? Line_Jog : Line_Prefix;
    else {
        for(uint_fast16_t idx = 0; idx < jog.len; idx++)
            rx_put(jog.data[idx]);
        jog.len = 0;
        jog.state = Line_Pass;
    }
}

// Read one frame, returns false on bus error. *more is set when the device flags more data.
static bool read_frame (bool *more)
{
    uint8_t frame[I2C_STREAM_FRAME_SIZE];

    *more = false;

    if(!i2c_receive(I2C_STREAM_ADDRESS, frame, sizeof(frame), true)) {
        stats.rd_errors++;
        stats.rd_last_err = i2c_get_last_result();
        connected = false;
        return false;
    }

    connected = true;

    uint_fast8_t count = frame[0] & I2C_STREAM_HDR_COUNT, idx;

    if(count > I2C_STREAM_MAX_DATA)
        count = I2C_STREAM_MAX_DATA;

    stats.frames_rd++;
    stats.bytes_rd += count;

    for(idx = 1; idx <= count; idx++)
        rx_add(frame[idx]);

    *more = !!(frame[0] & I2C_STREAM_HDR_MORE) && count > 0;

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

static bool i2cPutC (const uint8_t c)
{
    uint_fast16_t next_head = BUFNEXT(txbuf.head, txbuf);

    static bool blocking = false;

    while(txbuf.tail == next_head) {        // Buffer full, block until space is available...
        // ...unless nobody is listening, or we are called from within an I2C transfer or
        // from a task run by an outer blocking wait: waiting there would recurse without bound.
        if(!connected || busy || blocking)
            return false;
        write_task(NULL);                   // Flush a frame now.
        if(txbuf.tail == next_head) {
            blocking = true;
            bool ok = hal.stream_blocking_callback();
            blocking = false;
            if(!ok)
                return false;
        }
    }

    if(txbuf.tail == txbuf.head)            // Restart the no-ACK timeout when output starts.
        last_tx_ok = hal.get_elapsed_ticks();

    txbuf.data[txbuf.head] = c;
    txbuf.head = next_head;

    schedule_write();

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
        stats.wr_nacks++;
        stats.wr_last_err = i2c_get_last_result();
        // Device busy (NACK): keep the data and retry shortly, unless it has
        // not accepted anything for a while or is already known to be absent.
        if(!connected || hal.get_elapsed_ticks() - last_tx_ok > I2C_STREAM_TX_TIMEOUT_MS) {
            stats.wr_drops += BUFCOUNT(txbuf.head, txbuf.tail, TX_BUFFER_SIZE);
            txbuf.tail = txbuf.head;
            connected = false;
        }
        return false;
    }

    txbuf.tail = tail;
    stats.frames_wr++;
    stats.bytes_wr += count;
    last_tx_ok = hal.get_elapsed_ticks();
    connected = true;

    return true;
}

// ---- Foreground tasks ----

// Writes one frame per run and reschedules itself while output is pending.
static void write_task (void *data)
{
    write_scheduled = false;

    if(busy || txbuf.tail == txbuf.head)
        return;

    busy = true;
    bool ok = write_frame();
    busy = false;

    if(txbuf.tail != txbuf.head) {
        if(ok)
            schedule_write();
        else if(!write_scheduled) {         // NACK: device receive buffer full, retry shortly.
            write_scheduled = true;
            task_add_delayed(write_task, NULL, I2C_STREAM_NACK_RETRY_MS);
        }
    }
}

// Reads one frame per run and reschedules itself while the device has more.
static void read_task (void *data)
{
    read_scheduled = false;

    if(rx_disabled)
        return;

    if(busy) {                              // Re-entered from a blocking write, try again later.
        schedule_read();
        return;
    }

    // No room for a full frame: leave the data in the device (strobe stays asserted)
    // and resume from i2cGetC() once the buffer has drained.
    if(i2cRxFree() < I2C_STREAM_MAX_DATA) {
        rx_blocked = true;
        return;
    }

    bool more;

    busy = true;
    bool ok = read_frame(&more);
    busy = false;

    if(ok && (more || strobe_asserted))
        schedule_read();
    else if(!ok && strobe_asserted && !read_scheduled) {
        // The strobe is level-held, no new edge will come: retry the failed read shortly.
        read_scheduled = true;
        task_add_delayed(read_task, NULL, I2C_STREAM_RD_RETRY_MS);
    }
}

ISR_CODE static bool ISR_FUNC(i2c_strobe_handler)(uint_fast8_t id, bool asserted)
{
    if((strobe_asserted = asserted)) {
        stats.strobes++;
        schedule_read();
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

    if(!newopt) {
        report_plugin("I2C stream", "0.04");

        hal.stream.write("[I2C STREAM:");
        hal.stream.write(connected ? "conn" : "noconn");
        hal.stream.write(strobe_asserted ? ",strobe" : ",nostrobe");
        hal.stream.write(",strobes="); hal.stream.write(uitoa(stats.strobes));
        hal.stream.write(",rd="); hal.stream.write(uitoa(stats.frames_rd));
        hal.stream.write("/"); hal.stream.write(uitoa(stats.bytes_rd));
        hal.stream.write(",rderr="); hal.stream.write(uitoa(stats.rd_errors));
        hal.stream.write("("); hal.stream.write(stats.rd_last_err < 0 ? "-" : ""); hal.stream.write(uitoa(stats.rd_last_err < 0 ? -stats.rd_last_err : stats.rd_last_err)); hal.stream.write(")");
        hal.stream.write(",wr="); hal.stream.write(uitoa(stats.frames_wr));
        hal.stream.write("/"); hal.stream.write(uitoa(stats.bytes_wr));
        hal.stream.write(",wrnack="); hal.stream.write(uitoa(stats.wr_nacks));
        hal.stream.write("("); hal.stream.write(stats.wr_last_err < 0 ? "-" : ""); hal.stream.write(uitoa(stats.wr_last_err < 0 ? -stats.wr_last_err : stats.wr_last_err)); hal.stream.write(")");
        hal.stream.write(",wrdrop="); hal.stream.write(uitoa(stats.wr_drops));
        hal.stream.write(",txq="); hal.stream.write(uitoa(i2cTxCount()));
        hal.stream.write("]" ASCII_EOL);
    }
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

    on_report_options = grbl.on_report_options;
    grbl.on_report_options = onReportOptions;

    last_tx_ok = hal.get_elapsed_ticks();

    // The device may be powered later (pendant bridge), so register even if it does not answer now.
    hal.driver_cap.mpg_mode = stream_mpg_register(&stream, false, stream_mpg_check_enable);

    // Probe with a whole frame, after registering so that any data in it is routed to the MPG stream.
    // A short read would leave the rest of the frame in the device's FIFO. MORE chains further frames,
    // the strobe may already have been asserted before the IRQ was claimed.
    bool more;
    if((connected = read_frame(&more)) && more)
        schedule_read();

    return hal.driver_cap.mpg_mode;
}

#endif // I2C_STREAM_ENABLE
