/* SPDX-License-Identifier: CC0-1.0 */

#include "esp_io_expander_tca95xx_16bit.h"

esp_err_t io_expander_factory_entry_t(i2c_master_bus_handle_t bus, const uint16_t address,
                                      esp_io_expander_handle_t *expander)
{
    return esp_io_expander_new_i2c_tca95xx_16bit(bus, address, expander);
}
