/*
  spi_peripheral.c - SPI peripheral (slave) port for RP2040/RP2350, PL022 slave + DMA

  Part of grblHAL

  Copyright (c) 2026 Expatria Technologies Inc.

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
*/

/*
  Implements the SPI peripheral interface (spi_peripheral.h, currently in the EtherCAT plugin)
  for a port where an external controller is the SPI master. Enabled when the board map defines
  SPI_PERIPHERAL_PORT and SPI_PERIPHERAL_SCK/RX/TX/CS_PIN.

  The PL022 runs in slave mode, 8-bit frames. In mode 3 (CPHA 1) the PL022 slave accepts a
  continuous burst with CS held low for the whole frame, so one DMA channel per direction moves
  the frame without CPU involvement. (Modes with CPHA 0 need CS toggled per byte on the PL022 and
  are refused.)

  End of transaction = CS rising edge, taken as a GPIO edge interrupt on the CS pin (the pin's
  input path works while it is muxed to the SPI function). The handler checks that exactly one
  frame was moved, hands the received frame to the user, which writes the next transmit frame,
  and re-arms both DMA channels so the PL022 TX FIFO is primed long before the next CS falling
  edge.

  If the master clocked a different number of bytes the TX FIFO and the DMA channels are out of
  step, so the PL022 is reset and re-initialised before re-arming (spi_init() resets the block,
  which flushes both FIFOs).

  The PL022 slave needs clk_peri >= 12 x SCK: 12.5 MHz SCK at 150 MHz, 16.7 MHz at 200 MHz.
*/

#include <stdio.h>
#include <string.h>

#include "driver.h"

#if defined(SPI_PERIPHERAL_PORT)

#include "hardware/spi.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"

#include "spi_peripheral.h"

#if !defined(SPI_PERIPHERAL_SCK_PIN) || !defined(SPI_PERIPHERAL_RX_PIN) || !defined(SPI_PERIPHERAL_TX_PIN) || !defined(SPI_PERIPHERAL_CS_PIN)
#error "SPI peripheral: define SPI_PERIPHERAL_SCK/RX/TX/CS_PIN in the board map"
#endif

#if (SDCARD_ENABLE || ETHERNET_ENABLE) && defined(SPI_PORT) && SPI_PORT == SPI_PERIPHERAL_PORT
#error "SPI peripheral: SPI_PERIPHERAL_PORT is the SPI master port used by the SD card/Ethernet"
#endif

#ifndef SPI_PERIPHERAL_MAX_FRAME
#define SPI_PERIPHERAL_MAX_FRAME 128
#endif

#define PSPI            (SPI_PERIPHERAL_PORT == 0 ? spi0 : spi1)
#define PSPI_BAUD       1000000     // only used by spi_init(), the slave is clocked by the master

static int rx_ch = -1, tx_ch = -1;
static size_t frame_len;
static spi_cpol_t cpol;
static spi_peripheral_frame_ptr on_frame;
static spi_peripheral_stats_t stats;

static uint8_t rx_buf[SPI_PERIPHERAL_MAX_FRAME] __attribute__((aligned(4)));
static uint8_t tx_buf[SPI_PERIPHERAL_MAX_FRAME] __attribute__((aligned(4)));

static void spi_setup (void)
{
    spi_init(PSPI, PSPI_BAUD);          // resets the block: flushes both FIFOs, enables DMA requests
    spi_set_slave(PSPI, true);
    spi_set_format(PSPI, 8, cpol, SPI_CPHA_1, SPI_MSB_FIRST);
}

static void ISR_FUNC(dma_arm)(void)
{
    dma_channel_set_write_addr(rx_ch, rx_buf, false);
    dma_channel_set_trans_count(rx_ch, frame_len, false);
    dma_channel_set_read_addr(tx_ch, tx_buf, false);
    dma_channel_set_trans_count(tx_ch, frame_len, false);
    dma_start_channel_mask((1u << rx_ch) | (1u << tx_ch));
}

static void ISR_FUNC(cs_isr)(void)
{
    if(!(gpio_get_irq_event_mask(SPI_PERIPHERAL_CS_PIN) & GPIO_IRQ_EDGE_RISE))
        return;

    gpio_acknowledge_irq(SPI_PERIPHERAL_CS_PIN, GPIO_IRQ_EDGE_RISE);

    stats.transactions++;

    // The last byte may still be on its way from the RX FIFO to memory: give the DMA a moment.
    uint32_t spin = 64;
    while(dma_channel_is_busy(rx_ch) && spi_is_readable(PSPI) && --spin)
        tight_loop_contents();

    uint32_t rx_left = dma_channel_hw_addr(rx_ch)->transfer_count;
    size_t len = frame_len - rx_left;

    if(rx_left || dma_channel_hw_addr(tx_ch)->transfer_count || spi_is_readable(PSPI)) {
        // Short or long transaction: drop everything and start clean.
        if(spi_is_readable(PSPI))
            len = frame_len + 1;  // overlong, the excess is in the RX FIFO
        dma_channel_abort(rx_ch);
        dma_channel_abort(tx_ch);
        spi_setup();
        stats.resyncs++;
    }

    on_frame(rx_buf, len, tx_buf);

    dma_arm();
}

bool spi_peripheral_start (const spi_peripheral_cfg_t *cfg)
{
    static char descr[4][28];

    if(on_frame || cfg->frame_len == 0 || cfg->frame_len > SPI_PERIPHERAL_MAX_FRAME || !(cfg->mode & 1) || !cfg->on_frame)
        return false;

    if((rx_ch = dma_claim_unused_channel(false)) < 0)
        return false;

    if((tx_ch = dma_claim_unused_channel(false)) < 0) {
        dma_channel_unclaim(rx_ch);
        return false;
    }

    frame_len = cfg->frame_len;
    cpol = (cfg->mode & 2) ? SPI_CPOL_1 : SPI_CPOL_0;
    on_frame = cfg->on_frame;
    if(cfg->tx_first)
        memcpy(tx_buf, cfg->tx_first, frame_len);

    spi_setup();

    gpio_set_function(SPI_PERIPHERAL_SCK_PIN, GPIO_FUNC_SPI);
    gpio_set_function(SPI_PERIPHERAL_RX_PIN, GPIO_FUNC_SPI);
    gpio_set_function(SPI_PERIPHERAL_TX_PIN, GPIO_FUNC_SPI);
    gpio_set_function(SPI_PERIPHERAL_CS_PIN, GPIO_FUNC_SPI);
    gpio_pull_up(SPI_PERIPHERAL_CS_PIN);  // idle deselected while the master is in reset

    dma_channel_config dcfg = dma_channel_get_default_config(rx_ch);
    channel_config_set_transfer_data_size(&dcfg, DMA_SIZE_8);
    channel_config_set_read_increment(&dcfg, false);
    channel_config_set_write_increment(&dcfg, true);
    channel_config_set_dreq(&dcfg, spi_get_dreq(PSPI, false));
    dma_channel_configure(rx_ch, &dcfg, rx_buf, &spi_get_hw(PSPI)->dr, frame_len, false);

    dcfg = dma_channel_get_default_config(tx_ch);
    channel_config_set_transfer_data_size(&dcfg, DMA_SIZE_8);
    channel_config_set_read_increment(&dcfg, true);
    channel_config_set_write_increment(&dcfg, false);
    channel_config_set_dreq(&dcfg, spi_get_dreq(PSPI, true));
    dma_channel_configure(tx_ch, &dcfg, &spi_get_hw(PSPI)->dr, tx_buf, frame_len, false);

    dma_arm();

    // grblHAL has no SPI slave pin functions, so these are reported with the master names.
    const char *name = cfg->name ? cfg->name : "SPI peripheral";
    snprintf(descr[0], sizeof(descr[0]), "%.12s SCK (slave)", name);
    snprintf(descr[1], sizeof(descr[1]), "%.12s MOSI (RX)", name);
    snprintf(descr[2], sizeof(descr[2]), "%.12s MISO (TX)", name);
    snprintf(descr[3], sizeof(descr[3]), "%.12s CS (slave)", name);

    static periph_pin_t pins[] = {
        { .function = Output_SPICLK, .group = PinGroup_SPI, .pin = SPI_PERIPHERAL_SCK_PIN },
        { .function = Output_MOSI,   .group = PinGroup_SPI, .pin = SPI_PERIPHERAL_RX_PIN },
        { .function = Input_MISO,    .group = PinGroup_SPI, .pin = SPI_PERIPHERAL_TX_PIN },
        { .function = Output_SPICS,  .group = PinGroup_SPI, .pin = SPI_PERIPHERAL_CS_PIN }
    };

    for(uint_fast8_t i = 0; i < sizeof(pins) / sizeof(periph_pin_t); i++) {
        pins[i].description = descr[i];
        hal.periph_port.register_pin(&pins[i]);
    }

    // Highest order priority: runs before the SDK's default GPIO callback that the driver uses.
    gpio_add_raw_irq_handler_with_order_priority(SPI_PERIPHERAL_CS_PIN, cs_isr, PICO_SHARED_IRQ_HANDLER_HIGHEST_ORDER_PRIORITY);
    gpio_acknowledge_irq(SPI_PERIPHERAL_CS_PIN, GPIO_IRQ_EDGE_RISE);
    gpio_set_irq_enabled(SPI_PERIPHERAL_CS_PIN, GPIO_IRQ_EDGE_RISE, true);
    irq_set_enabled(IO_IRQ_BANK0, true);

    return true;
}

const spi_peripheral_stats_t *spi_peripheral_stats (void)
{
    return &stats;
}

#endif // SPI_PERIPHERAL_PORT
