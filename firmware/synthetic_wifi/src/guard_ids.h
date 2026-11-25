#pragma once
/* guard_ids.h - sub-codes shared by the sensor crumb/block hooks (Task 9) and the
 * guard/breadcrumb layer (Task 12b). No includes: usable from host tests. */
#include <stdint.h>
enum Guardable : uint8_t { GD_BME = 2, GD_SHT = 3, GD_ADS = 4, GD_MLX = 5, GD_DS = 6, GD_RAIN = 7 };
