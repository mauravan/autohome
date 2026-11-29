#pragma once
#include <vector>
#include "esphome/core/application.h"
#include "esphome/core/component.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/sensirion_common/i2c_sensirion.h"

namespace esphome::scd4x {

enum ErrorCode : uint8_t {
  COMMUNICATION_FAILED,
  SERIAL_NUMBER_IDENTIFICATION_FAILED,
  MEASUREMENT_INIT_FAILED,
  FRC_FAILED,
  UNKNOWN,
};

enum MeasurementMode : uint8_t {
  PERIODIC,
  LOW_POWER_PERIODIC,
  SINGLE_SHOT,
  SINGLE_SHOT_RHT_ONLY,
};

class SCD4XComponent final : public PollingComponent, public sensirion_common::SensirionI2CDevice {
 public:
  void setup() override;
  void dump_config() override;
  void update() override;
  void on_safe_shutdown() override;

  /// Power-cycled single-shot helpers. power_down() is idempotent; wake_up() ignores the
  /// wake_up NACK (datasheet 3.10.4) and waits the 30 ms max command duration.
  bool power_down();
  void wake_up();
  bool is_powered_down() const { return this->powered_down_; }

  void set_automatic_self_calibration(bool asc) { enable_asc_ = asc; }
  void set_altitude_compensation(uint16_t altitude) { altitude_compensation_ = altitude; }
  void set_ambient_pressure_compensation(float pressure_in_hpa);
  void set_ambient_pressure_source(sensor::Sensor *pressure) { ambient_pressure_source_ = pressure; }
  void set_temperature_offset(float offset) { temperature_offset_ = offset; };

  void set_co2_sensor(sensor::Sensor *co2) { co2_sensor_ = co2; }
  void set_temperature_sensor(sensor::Sensor *temperature) { temperature_sensor_ = temperature; };
  void set_humidity_sensor(sensor::Sensor *humidity) { humidity_sensor_ = humidity; }
  void set_measurement_mode(MeasurementMode mode) { measurement_mode_ = mode; }
  /// Vendored (pinned to esphome 2026.10.1 — re-apply on upgrades):
  /// BLE battery builds light-sleep through the identify waits, so setup() must not
  /// schedule its timeout-based identification; co2-node-base.yaml drives
  /// stop/configure_() synchronously instead (its on_boot priority 100).
  void set_skip_setup_identify(bool skip) { this->skip_setup_identify_ = skip; }
  bool perform_forced_calibration(uint16_t current_co2_concentration);
  bool factory_reset();

  static constexpr uint8_t IDENTIFY_ATTEMPTS = 4;
  void identify_(uint8_t attempts_left);
  void identify_retry_(uint8_t attempts_left);
  bool configure_();
  bool update_ambient_pressure_compensation_(uint16_t pressure_in_hpa);
  bool start_measurement_();

  sensor::Sensor *co2_sensor_{nullptr};
  sensor::Sensor *temperature_sensor_{nullptr};
  sensor::Sensor *humidity_sensor_{nullptr};
  sensor::Sensor *ambient_pressure_source_{nullptr};  // used for compensation
  float temperature_offset_;
  uint16_t altitude_compensation_{0};
  uint16_t ambient_pressure_{0};  // Per datasheet, valid values are 700 to 1200 hPa; 0 is a valid sentinel value
  bool initialized_{false};
  bool skip_setup_identify_{false};  // vendored: see set_skip_setup_identify
  bool powered_down_{false};
  bool enable_asc_{false};
  ErrorCode error_code_;
  MeasurementMode measurement_mode_{PERIODIC};
};

}  // namespace esphome::scd4x
