/****************************************************************************
 * boards/xtensa/esp32s3/esp32s3-eye/src/esp32s3_buttons.c
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.  The
 * ASF licenses this file to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance with the
 * License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 ****************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <assert.h>
#include <debug.h>
#include <stdbool.h>

#include <nuttx/arch.h>
#include <nuttx/board.h>
#include <nuttx/irq.h>

#include "esp32s3_gpio.h"
#include "hardware/esp32s3_gpio_sigmap.h"

#include "esp32s3-eye.h"

/****************************************************************************
 * Public Functions
 ****************************************************************************/
static const uint32_t g_buttons[BOARD_NBUTTONS] =
{
  BUTTON_BOOT, BUTTON_2, BUTTON_3, BUTTON_4, BUTTON_5, BUTTON_6
};
/****************************************************************************
 * Name: board_button_initialize
 *
 * Description:
 *   board_button_initialize() must be called to initialize button resources.
 *   After that, board_buttons() may be called to collect the current state
 *   of all buttons or board_button_irq() may be called to register button
 *   interrupt handlers.
 *
 ****************************************************************************/


uint32_t board_button_initialize(void)
{
  for (int i = 0; i < BOARD_NBUTTONS; i++)
    {
      esp32s3_configgpio(g_buttons[i], INPUT_FUNCTION_2 | PULLUP);
    }
  return BOARD_NBUTTONS;
}

/****************************************************************************
 * Name: board_buttons
 *
 * Description:
 *   After board_button_initialize() has been called, board_buttons() may be
 *   called to collect the state of all buttons.  board_buttons() returns an
 *   8-bit bit set with each bit associated with a button.  See the
 *   BUTTON_*_BIT  definitions in board.h for the meaning of each bit.
 *
 ****************************************************************************/

uint32_t board_buttons(void)
{
  uint32_t ret = 0;
  for (int i = 0; i < BOARD_NBUTTONS; i++)
    {
      /* 低电平表示按下 */
      if (!esp32s3_gpioread(g_buttons[i]))
        {
          ret |= (1 << i);
        }
    }
  return ret;
}

/****************************************************************************
 * Name: board_button_irq
 *
 * Description:
 *   board_button_irq() may be called to register an interrupt handler that
 *   will be called when a button is depressed or released.  The ID value is
 *   a button enumeration value that uniquely identifies a button resource.
 *   See the BUTTON_* definitions in board.h for the meaning of enumeration
 *   value.
 *
 ****************************************************************************/

#ifdef CONFIG_ARCH_IRQBUTTONS
int board_button_irq(int id, xcpt_t irqhandler, void *arg)
{
  if (id >= BOARD_NBUTTONS) return -EINVAL;
  int irq = ESP32S3_PIN2IRQ(g_buttons[id]);
  
  esp32s3_gpioirqdisable(irq);
  if (irqhandler != NULL)
    {
      irq_attach(irq, irqhandler, arg);
      esp32s3_gpioirqenable(irq, CHANGE);
    }
  return OK;
}
#endif
