# BQ27220

The [BQ27220](https://www.ti.com/product/BQ27220) is a single-cell Li-Ion battery fuel gauge IC that provides precise battery status monitoring, including state of charge (SoC), remaining capacity, state of health (SoH), and other critical parameters. This component provides a driver implementation for the BQ27220 in embedded systems, supporting communication via the I2C interface with the host controller. 

In addition to the basic functionality, the component also include a tool [sample-data-app](tools/sample-data-app), which can be used to monitor the battery status in real-time and print data with CSV format for Gauging Parameter Calculator.

## Example of usage

``` c

#define I2C_MASTER_SCL_IO          GPIO_NUM_1         /*!< gpio number for I2C master clock */
#define I2C_MASTER_SDA_IO          GPIO_NUM_2         /*!< gpio number for I2C master data  */

// Default Gauging Parameter
static const parameter_cedv_t default_cedv = {
    .full_charge_cap = 650,
    .design_cap = 650,
    .reserve_cap = 0,
    .near_full = 200,
    .self_discharge_rate = 20,
    .EDV0 = 3490,
    .EDV1 = 3511,
    .EDV2 = 3535,
    .EMF = 3670,
    .C0 = 115,
    .R0 = 968,
    .T0 = 4547,
    .R1 = 4764,
    .TC = 11,
    .C1 = 0,
    .DOD0 = 4147,
    .DOD10 = 4002,
    .DOD20 = 3969,
    .DOD30 = 3938,
    .DOD40 = 3880,
    .DOD50 = 3824,
    .DOD60 = 3794,
    .DOD70 = 3753,
    .DOD80 = 3677,
    .DOD90 = 3574,
    .DOD100 = 3490,
};

// Default Gauging Config
static const gauging_config_t default_config = {
    .CCT = 1,
    .CSYNC = 0,
    .EDV_CMP = 0,
    .SC = 1,
    .FIXED_EDV0 = 0,
    .FCC_LIM = 1,
    .FC_FOR_VDQ = 1,
    .IGNORE_SD = 1,
    .SME0 = 0,
};

static i2c_bus_handle_t i2c_bus = NULL;
static bq27220_handle_t bq27220 = NULL;

i2c_config_t conf = {
    .mode = I2C_MODE_MASTER,
    .sda_io_num = I2C_MASTER_SDA_IO,
    .sda_pullup_en = GPIO_PULLUP_ENABLE,
    .scl_io_num = I2C_MASTER_SCL_IO,
    .scl_pullup_en = GPIO_PULLUP_ENABLE,
    .master.clk_speed = 400 * 1000,
};
i2c_bus = i2c_bus_create(I2C_NUM_0, &conf);

bq27220_config_t bq27220_cfg = {
    .i2c_bus = i2c_bus,
    .cfg = &default_config,
    .cedv = &default_cedv,
    .skip_profile_init = false,
};
bq27220 = bq27220_create(&bq27220_cfg);

```

During initialization, the driver verifies all non-learned fields in the configured battery profile. It skips CONFIG UPDATE when the stored profile matches, otherwise it writes the required data-memory ranges, waits for gauge reinitialization, verifies the complete profile, and seals the gauge. `bq27220_create()` returns `NULL` if communication, update, or verification fails.

For small-capacity cells where the ROM defaults (`Taper=100 mA`, `Dsg=60 mA`, `Chg=75 mA`, `Quit=40 mA`) exceed the actual charge/discharge currents, set the optional `taper_current`, `dsg_current_thresh`, `chg_current_thresh`, and `quit_current` fields in `parameter_cedv_t`. Leaving any of them at `0` preserves the existing gauge value without extra Data Memory transfers.

Set `skip_profile_init` to `true` to make `bq27220_create()` skip profile verification, security transitions, and Data Memory updates. This fast path only probes the device and leaves its security state unchanged. It is intended for gauges that were already configured or have the required profile in OTP. RAM profile values are lost after a gauge power-on reset.

After fast creation, the profile can be explicitly checked and updated when the application is ready for the potentially blocking operation. It uses the same verification as `bq27220_create()` and skips CONFIG UPDATE when the stored profile already matches:

``` c
esp_err_t ret = bq27220_update_profile(bq27220, &default_config, &default_cedv);
```
