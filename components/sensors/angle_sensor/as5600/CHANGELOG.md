# ChangeLog

## v0.2.0 - 2026-11-26

- Add an angle source parameter to the angle getter APIs, allowing each read to select RAW ANGLE or hardware-processed ANGLE.
- Rename `as5600_get_angle_raw()` to `as5600_get_angle_counts()` so getter names consistently identify the output format: counts, degrees, or radians.

## v0.1.0 - 2026-04-20

- Initial version of AS5600 I2C angle sensor driver