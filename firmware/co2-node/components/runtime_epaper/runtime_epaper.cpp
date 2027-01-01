#include "runtime_epaper.h"

#include <esp_attr.h>

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::runtime_epaper {
static const char *const TAG = "runtime_epaper";

namespace {
struct RenderState {
  uint32_t magic;              // signature gate below is valid
  uint32_t signature;
  uint32_t panel_magic;        // the panel is showing an image this firmware wrote
  uint32_t values_magic;       // that image was drawn from real sensor readings
  uint16_t partial_refreshes;  // Mode 2 refreshes since the last Mode 1 cleanup
  uint16_t prev_co2;           // CO2 of the wake whose values are on the glass
  uint8_t trend_valid;         // prev_co2 is trustworthy
};
RTC_NOINIT_ATTR RenderState render_state;
constexpr uint32_t RENDER_MAGIC = 0x434F3247u;  // bumped: RenderState layout changed, stale RTC state must not be trusted
}  // namespace

bool RuntimeEPaper::needs_render(uint32_t signature) const {
  return render_state.magic != RENDER_MAGIC || render_state.signature != signature;
}

bool RuntimeEPaper::panel_has_values() const {
  return render_state.panel_magic == RENDER_MAGIC && render_state.values_magic == RENDER_MAGIC;
}

void RuntimeEPaper::commit_render(uint32_t signature, bool has_values) {
  render_state.magic = RENDER_MAGIC;
  render_state.signature = signature;
  render_state.values_magic = has_values ? RENDER_MAGIC : 0;
}

void RuntimeEPaper::force_render() {
  render_state.magic = 0;
  render_state.values_magic = 0;   // the glass content is not trusted after a cold boot
  render_state.panel_magic = 0;    // ...including for take_full_refresh_'s decision
}

bool RuntimeEPaper::get_prev_co2(uint16_t &ppm) const {
  if (render_state.magic != RENDER_MAGIC || render_state.trend_valid == 0)
    return false;
  ppm = render_state.prev_co2;
  return true;
}

void RuntimeEPaper::set_prev_co2(uint16_t ppm) {
  render_state.prev_co2 = ppm;
  render_state.trend_valid = 1;
}

void RuntimeEPaper::clear_prev_co2() {
  render_state.trend_valid = 0;
}

void WaveformEPaperSSD1683::refresh_screen(bool /*partial*/) {
  const bool full = this->full_;
  this->full_ = true;  // one-shot: anything not explicitly marked partial refreshes fully
  this->reseed_red_after_refresh_ = !full;
  if (full) {
    if (this->gdey_42_) {
      ESP_LOGD(TAG, "Refresh: GDEY042T81 full (0xD7)");
      this->cmd_data(0x21, {0x40, 0x00});  // bypass RED as 0, single chip
      this->cmd_data(0x1A, {0x6E});        // fixed temperature register, as waveshare_epaper GDEY042T81
      this->cmd_data(0x22, {0xD7});        // full update with fixed-temp OTP waveform
      this->command(0x20);
    } else {
      ESP_LOGD(TAG, "Refresh: Mode 1 (full)");
      epaper_spi::EPaperSSD1683::refresh_screen(false);
    }
  } else if (this->custom_partial_lut_) {
    ESP_LOGD(TAG, "Refresh: custom SSD1681 partial LUT");
    // 153-byte SSD1681 LUT (register 0x32), layout documented in Fastwave-Eink-Driver
    // SSD1681-1.54.md: bytes 0..59 VS (5 blocks x 12 groups), 60..143 group timing
    // (12 groups x [TPA,TPB,SRAB,TPC,TPD,SRCD,RP], repeats are n+1), 144..149 FR.
    uint8_t lut[153] = {};
    lut[3 * 12 + 0] = 0x20;  // LUT3 (WB, ends black): phase B = VSL (-15 V)
    lut[2 * 12 + 0] = 0x10;  // LUT2 (BW, ends white): phase B = VSH1 (+15 V)
    lut[60 + 1] = 5;         // group 0 TPB: 5 drive frames
    lut[60 + 3] = 1;         // group 0 TPC: 1 VSS settle frame
    for (uint8_t i = 0; i < 6; i++)
      lut[144 + i] = 0x44;   // FR 0x04 (100 Hz) for all 12 groups
    this->cmd_data(0x32, lut, sizeof(lut));
    this->cmd_data(0x3F, {0x07});              // EOPT: drop 2 discharge frames
    this->cmd_data(0x04, {0x41, 0xA8, 0x32});  // VSH1 +15 V, VSH2 +5 V, VSL -15 V
    this->cmd_data(0x2C, {0x08});              // VCOM -0.2 V
    this->cmd_data(0x21, {0x00, 0x00});        // RED/BW normal
    this->cmd_data(0x22, {0xCC});              // clock+analog+mode2+display; b4=0 keeps custom LUT
    this->command(0x20);
  } else {
    ESP_LOGD(TAG, "Refresh: Mode 2 (no flash)");
    // 0x21=0x00 leaves RED normal (no 0x80 inversion) so the preserved 0x26 baseline
    // compares correctly against the new 0x24 image; do not send 0x3C=0x80 here.
    // power_off() re-seeds 0x26 after this refresh so the next partial compares against this frame.
    this->cmd_data(0x21, {0x00, 0x00});
    this->cmd_data(0x22, {0xFC});
    this->command(0x20);
  }
  this->refresh_issued_ = true;
}

bool WaveformEPaperSSD1683::transfer_data() {
  if (this->full_)
    // Both planes (upstream writes 0x26, then 0x24): the next partial refresh diffs the new
    // image in 0x24 against the previous-frame plane 0x26, so a full must sync 0x26 to the
    // image it displays (GxEPD2 writeImageForFullRefresh). Writing 0x24 only - as
    // waveshare_epaper's GDEY042T81 full does, having no partials - leaves 0x26 stale and
    // the first partial after a full drives the whole screen against a garbage old plane.
    return epaper_spi::EPaperSSD1683::transfer_data();
  if (this->current_data_index_ == 0) {
    this->set_window();
    this->send_red_ = false;
  }
  return epaper_spi::EPaperSSD1683::transfer_data();
}

void WaveformEPaperSSD1683::power_off() {
  if (this->reseed_red_after_refresh_) {
    this->reseed_red_after_refresh_ = false;
    ESP_LOGD(TAG, "Reseeded 0x26 previous-frame baseline");
    this->x_low_ = 0;
    this->x_high_ = this->width_;
    this->y_low_ = 0;
    this->y_high_ = this->height_;
    this->send_red_ = true;
    this->current_data_index_ = 0;
    while (!epaper_spi::EPaperSSD1683::transfer_data()) {
      if (this->current_data_index_ == 0)
        break;
      App.feed_wdt();
    }
    this->send_red_ = true;
    this->current_data_index_ = 0;
    this->x_low_ = this->width_;
    this->x_high_ = 0;
    this->y_low_ = this->height_;
    this->y_high_ = 0;
  }
  epaper_spi::EPaperMono::power_off();
}

void WaveformEPaperSSD1683::deep_sleep() {
  // Panel VCC is permanently on, so Mode 1 retains controller RAM across wakes. Mode 2 partial
  // refresh needs the stored previous-plane RAM (0x26) as its baseline; Mode 2 deep sleep
  // discards it. Mode 1 costs ~2 µA more on SSD1683 (3 µA vs 1 µA typ) — required for correct
  // partial refresh.
  ESP_LOGD(TAG, "Deep sleep mode 1 (RAM retained)");
  this->cmd_data(0x10, {0x01});
}

bool WaveformEPaperSSD1683::initialise(bool partial) {
  delay(10);  // EPaperBase releases RST then initialises immediately; SSD1681 needs a SWRESET-to-config wait too
  if (this->gdey_42_)
    delay(10);  // GDEY042T81 needs a 10 ms high hold
  return epaper_spi::EPaperSSD1683::initialise(partial);
}

bool WaveformEPaperSSD1683::reset() {
  this->reseed_red_after_refresh_ = false;
  if (this->reset_pin_ == nullptr) {
    this->command(0x12);
    return true;
  }
  if (this->state_ == epaper_spi::EPaperState::RESET) {
    this->reset_pin_->digital_write(false);
    return false;
  }
  this->reset_pin_->digital_write(true);
  uint32_t start = millis();
  while (this->busy_pin_ != nullptr && this->busy_pin_->digital_read() &&
         millis() - start < 50) {
    delay(1);
  }
  if (this->busy_pin_ != nullptr && this->busy_pin_->digital_read())
    ESP_LOGW(TAG, "panel BUSY did not release after hardware reset");
  delay(10);
  this->command(0x12);
  return true;
}

bool RuntimeEPaper::take_full_refresh_() {
  if (this->force_full_ || render_state.panel_magic != RENDER_MAGIC) {
    this->force_full_ = false;
    render_state.partial_refreshes = 0;
    return true;
  }
  if (++render_state.partial_refreshes >= this->partial_refresh_limit_) {
    render_state.partial_refreshes = 0;
    return true;
  }
  return false;
}

display::DisplayRotation RuntimeEPaper::add_90_(display::DisplayRotation r) {
  return static_cast<display::DisplayRotation>((static_cast<int>(r) + 90) % 360);
}

void RuntimeEPaper::set_rotation(display::DisplayRotation rotation) {
  display::Display::set_rotation(rotation);
  this->apply_rotations_();
}

void RuntimeEPaper::apply_rotations_() {
  // 1.54" is mounted 90 degrees relative to the 4.2" landscape panel.
  this->small_.set_rotation(add_90_(this->rotation_));
  this->large_.set_rotation(this->rotation_);
}

void RuntimeEPaper::setup() {
  for (auto *panel : {&this->small_, &this->large_}) {
    panel->set_dc_pin(this->dc_pin_);
    panel->set_reset_pin(this->reset_pin_);
    panel->set_busy_pin(this->busy_pin_);
    panel->set_spi_parent(this->parent_);
    panel->set_cs_pin(this->cs_);
    panel->set_data_rate(this->data_rate_);
    panel->set_mode(this->mode_);
    panel->set_auto_clear(false);       // the outer forwards the page drawing
    panel->set_full_update_every(1);   // keep upstream on a full-window transfer: this firmware redraws the
                                       // whole page, so every refresh rewrites all panel RAM and the waveform
                                       // is chosen in refresh_screen() instead
  }
  this->small_.set_reset_duration(10);
  this->large_.set_reset_duration(10);
  this->small_.set_custom_partial_lut(true);  // 153-byte LUT is SSD1681-only; large_ (SSD1683) stays on OTP partial
  this->large_.set_gdey_42(true);
  this->apply_rotations_();

  this->panel_ = this->requested_panel_;
  this->active_ = this->panel_ == PANEL_42 ? &this->large_ : &this->small_;
  this->active_->setup();               // buffer + pins + SPI, no panel init yet
  if (this->panel_ == PANEL_42) {
    this->setup_42_ = true;
  } else {
    this->setup_154_ = true;
  }
}

void RuntimeEPaper::update() {
  this->last_update_ok_ = false;
  if (this->active_ == nullptr)
    return;

  // 4.2" SSD1683 always full-refreshes: its OTP partial (0x22=0xFC) is only sound windowed to
  // the changed rectangle (GxEPD2), but this firmware redraws the whole page every wake, so
  // full-window partials pulse every pixel each wake - unchanged white drifts grey and flipped
  // pixels land brighter than the background (white-shadow ghosting after a few wakes).
  const bool full = this->panel_ == PANEL_42 || this->take_full_refresh_();
  // Valid durations: ~1.5 s full / ~230 ms partial on the 1.54", ~1.4 s full on the 4.2";
  // the observed abort finishes in ~84 ms, so 600/150/250 ms separates real from aborted.
  const uint32_t min_elapsed_ms = this->panel_ == PANEL_42 ? 250 : (full ? 600 : 150);
  // A real SSD1683 refresh holds BUSY for at least ~300 ms (partial) to ~1.4 s (full), so a
  // state-machine run that finishes in <250 ms never refreshed: the POWER_OFF wait-for-idle
  // passed before BUSY asserted (or the panel never woke from deep sleep) and the old image
  // stays on the glass — observed 2026-12-31: an 84 ms "full" refresh left the setup QR up
  // indefinitely because panel_magic + the committed signature then suppressed re-renders.
  // Retry twice with growing settle delays; if all attempts fail, leave panel_magic clear
  // so the next wake / script retry force-renders.
  static constexpr uint32_t settle_ms[] = {0, 200, 500};
  for (int attempt = 0; attempt < 3; attempt++) {
    if (settle_ms[attempt] > 0)
      delay(settle_ms[attempt]);        // let an aborted refresh settle before re-driving
    this->active_->set_full_refresh(full);
    this->active_->clear_refresh_issued();
    this->do_update_();                 // clears white, runs the current page lambda
    this->active_->update();            // starts the epaper_spi state machine
    uint32_t start = millis();
    // Hold the state machine after the refresh command until BUSY asserts: upstream advances
    // REFRESH_SCREEN -> POWER_OFF on the next pump (~1 ms), and its wait-for-idle passes if
    // BUSY is still low, issuing deep-sleep over a refresh that never started. Partial
    // refreshes assert BUSY immediately; full ones (and the boot render, masked by reset/init
    // BUSY still being high) expose the race. Give up gating after 2 s (panel asleep/dead):
    // the duration+busy check below then fails the attempt and the retry above re-drives it.
    bool busy_seen = this->busy_pin_ == nullptr;  // no pin configured: nothing to observe
    bool gate_open = busy_seen;
    uint32_t refresh_issued_ms = 0;
    while (this->active_->is_updating()) {
      if (!gate_open && this->active_->refresh_issued()) {
        if (this->busy_pin_->digital_read()) {
          busy_seen = true;
          gate_open = true;
        } else {
          if (refresh_issued_ms == 0)
            refresh_issued_ms = millis();
          if (millis() - refresh_issued_ms < 2000) {
            App.feed_wdt();
            delay(1);
            continue;                   // do not pump into POWER_OFF yet
          }
          gate_open = true;             // BUSY never asserted: pump on, attempt fails below
        }
      }
      this->active_->loop();            // pump the non-blocking state machine
      App.feed_wdt();
      delay(1);                         // BUSY poll; the CPU must stay awake for the whole frame
      if (millis() - start > 15000) {
        ESP_LOGW(TAG, "e-paper update did not finish within 15s");
        break;
      }
    }
    uint32_t elapsed = millis() - start;
    if (!this->active_->is_updating() && elapsed >= min_elapsed_ms && busy_seen) {
      render_state.panel_magic = RENDER_MAGIC;  // the panel now shows this image
      this->last_update_ok_ = true;
      return;
    }
    ESP_LOGW(TAG,
             "e-paper refresh did not run (updating=%d elapsed=%ums busy_seen=%d panel=%s full=%d min=%ums); %s",
             (int) this->active_->is_updating(), (unsigned) elapsed, (int) busy_seen,
             this->panel_ == PANEL_42 ? "4.2in" : "1.54in", (int) full,
             (unsigned) min_elapsed_ms,
             attempt < 2 ? "retrying" : "giving up until next wake");
    this->last_update_ok_ = false;
    render_state.panel_magic = 0;       // glass content unknown/not this image
    this->force_full_ = true;
    if (this->active_->is_updating())
      return;                           // state machine still wedged; a retry would be refused
  }
}

void RuntimeEPaper::apply_panel_change() {
  if (this->active_ == nullptr || this->requested_panel_ == this->panel_)
    return;

  this->panel_ = this->requested_panel_;
  this->active_ = this->panel_ == PANEL_42 ? &this->large_ : &this->small_;
  this->apply_rotations_();

  bool &done = this->panel_ == PANEL_42 ? this->setup_42_ : this->setup_154_;
  if (!done) {
    this->active_->setup();
    done = true;
  }
  this->active_->request_full_update();
  this->force_full_ = true;   // the newly selected panel may never have been written
  this->update();
}

int RuntimeEPaper::get_width() {
  return this->active_ != nullptr ? this->active_->get_width() : 200;
}
int RuntimeEPaper::get_height() {
  return this->active_ != nullptr ? this->active_->get_height() : 200;
}
int RuntimeEPaper::get_width_internal() {
  return this->active_ != nullptr ? this->active_->get_native_width() : 200;
}
int RuntimeEPaper::get_height_internal() {
  return this->active_ != nullptr ? this->active_->get_native_height() : 200;
}

void RuntimeEPaper::draw_pixel_at(int x, int y, Color color) {
  if (this->active_ == nullptr || this->is_point_clipped(x, y))
    return;
  // Preserve the old waveshare_epaper convention for this codebase:
  // COLOR_ON is ink (black), COLOR_OFF is paper (white). epaper_spi uses
  // luminance, so invert at the boundary.
  this->active_->draw_pixel_at(x, y, ~color);
}

void RuntimeEPaper::fill(Color color) {
  if (this->active_ != nullptr)
    this->active_->fill(~color);
}

void RuntimeEPaper::clear() {
  if (this->active_ != nullptr)
    this->active_->clear();             // epaper_spi clear = white paper
}

display::DisplayType RuntimeEPaper::get_display_type() {
  return this->active_ != nullptr ? this->active_->get_display_type()
                                  : display::DISPLAY_TYPE_BINARY;
}

void RuntimeEPaper::dump_config() {
  ESP_LOGCONFIG(TAG, "Runtime E-Paper:");
  ESP_LOGCONFIG(TAG, "  Active panel: %s",
                this->panel_ == PANEL_42 ? "4.2in 400x300" : "1.54in 200x200");
  ESP_LOGCONFIG(TAG, "  Full refresh every: %u partial refreshes", this->partial_refresh_limit_);
  LOG_PIN("  DC Pin: ", this->dc_pin_);
  LOG_PIN("  Reset Pin: ", this->reset_pin_);
  LOG_PIN("  Busy Pin: ", this->busy_pin_);
  LOG_PIN("  CS Pin: ", this->cs_);
}

}  // namespace esphome::runtime_epaper
