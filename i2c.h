/*
  i2c.h - I2C support for EEPROM, keypad and Trinamic plugins

  Part of grblHAL driver for RP2040

  Copyright (c) 2021-2023 Terje Io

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

#pragma once

#include "driver.h"
#include "grbl/plugins.h"

// Outcome of the last non-blocking (DMA) i2c_send(), for callers that need to know if it was acknowledged.
#define I2C_TX_RESULT 1

typedef enum {
    I2C_TxResult_OK = 0,
    I2C_TxResult_Pending,
    I2C_TxResult_Failed
} i2c_tx_result_t;

i2c_tx_result_t i2c_tx_result (void);

#if TRINAMIC_ENABLE == 2130 && TRINAMIC_I2C

#include "trinamic\trinamic2130.h"
#include "trinamic\TMC2130_I2C_map.h"

#define I2C_ADR_I2CBRIDGE 0x47

void I2C_DriverInit (TMC_io_driver_t *drv);

#endif
