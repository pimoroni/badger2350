#include "ssd1680.hpp"

#include <cstdlib>
#include <math.h>
#include <string.h>

#ifdef MICROPY_BUILD_TYPE
extern "C" {
#include "py/runtime.h"
}
#endif

namespace pimoroni {
  constexpr int WIDTH = 264;
  constexpr int HEIGHT = 176;

  uint32_t __attribute__((section(".uninitialized_data"))) __attribute__((aligned (4))) framebuffer[WIDTH * HEIGHT];

  uint8_t __attribute__((section(".uninitialized_data"))) backbuffer[(WIDTH * HEIGHT) / 8];

  // Waveform for partial updates. Each row drives one combination of previous
  // (WRAM_R) and new (WRAM_BW) pixel, so unchanged pixels are barely driven.
  //
  // From WF_PARTIAL_2IN9 in Waveshare's epd2in9_V2.py, with the rows reordered
  // because 1 is black here:
  //
  // Permission is hereby granted, free of charge, to any person obtaining a copy
  // of this software and associated documentation files (the "Software"), to deal
  // in the Software without restriction, including without limitation the rights
  // to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
  // copies of the Software, and to permit persons to whom the Software is
  // furnished to do so, subject to the following conditions:
  //
  // The above copyright notice and this permission notice shall be included in
  // all copies or substantial portions of the Software.
  //
  // THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
  // IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
  // FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
  // AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
  // LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  // OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
  // THE SOFTWARE.
  constexpr uint8_t PARTIAL_LUT[] = {
//    Group:
//    0     1     2     3     4     5     6     7     8     9     10    11
      0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L0 white to white
      0x40, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L1 white to black
      0x80, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L2 black to white
      0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L3 black to black
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L4
//    Phase:
//    L0    L1    L2    L3    L4    SR?   Repeat
      0x0A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, // Group0
      0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group1
      0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group2
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group3
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group4
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group5
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group6
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group7
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group8
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group9
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group10
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group11
//    Config:
      0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x00, 0x00, 0x00 // FR, XON
  };
  static_assert(sizeof(PARTIAL_LUT) == 153);
  constexpr size_t PARTIAL_LUT_REPEAT = 66; // Group0 repeat count

  enum reg {
    DOC      = 0x01,  // Set Gate Driver Output
    GDVC     = 0x03,  // Gate level voltage control
    SDVC     = 0x04,  // source driving voltage control
    BTST     = 0x0C,  // booster soft start
    DSM      = 0x10,  // deep sleep mode
    DEM      = 0x11,   // data entry mode
    SWR      = 0x12,  // SW RESET
    ADUS     = 0x20,  // activate display update
    DUC1     = 0x21,  // display update control 1
    DUC2     = 0x22,  // display update control 2
    WRAM_BW  = 0x24,  // Write RAM (Black White)
    WRAM_R   = 0x26,  // Write RAM (Red) or gray in our case.
    READ_RAM = 0x27,
    WVCOM    = 0x2C,  // write VCOM reg
    WLR      = 0x32,  // write LUT register
    BWCTRL   = 0x3C,  // border waveform control
    EOPT     = 0x3F,  // option for LUT end
    READ_RAM_OPT = 0x41, // read ram option
    SRX      = 0x44,  // set RAM x start/end pos
    SRY      = 0x45,  // set RAM y start/end pos
    SRXC     = 0x4E,  // set RAM x counter
    SRYC     = 0x4F,  // set RAM y counter
  };

  void SSD1680::set_blocking(bool blocking) {
    this->blocking = blocking;
  }

  bool SSD1680::is_busy() {
    if(BUSY == PIN_UNUSED) return false;
    return gpio_get(BUSY);
  }

  void SSD1680::busy_wait() {
    while(is_busy()) {
#ifdef MICROPY_BUILD_TYPE
      mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);
#endif
      tight_loop_contents();
    }
  }

  uint32_t *SSD1680::get_framebuffer() {
    return framebuffer;
  }

  void SSD1680::reset() {
    partial_base_valid = false;
    partial_pending = false;
    if(RESET == PIN_UNUSED) return;
    gpio_put(RESET, 0); sleep_ms(10);
    gpio_put(RESET, 1); sleep_ms(10);
    busy_wait();
  }

  bool SSD1680::set_update_speed(int update_speed) {
    (void)update_speed;
    return true;
  }

  void SSD1680::write_luts() {
    command(WLR, {
//    Group:
//    0     1     2     3     4     5     6     7     8     9     10    11
      0x40, 0x68, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L0
      0xA0, 0x65, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L1
      0xA8, 0x65, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L2
      0xAA, 0x65, 0x50, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L3
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // VS L4
    });
//    Phase:
//        L0    L1    L2    L3    L4    SR?             Repeat
    data({0x02, 0x00, 0x00, 0x05, 0x0A, 0x00, 0x00}); // Group0
    data({0x19, 0x19, 0x00, 0x02, 0x00, 0x00, 0x00}); // Group1
    data({0x05, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00}); // Group2

    // Remaining unused LUTs and config values
    data({
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group3
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group4
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group5
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group6
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group7
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group8
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group9
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group10
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // Group11
//    Config:
      0x44, 0x42, 0x22, 0x22, 0x23, 0x32, 0x00, 0x00, 0x00 // FR, XON
    });

    command(EOPT, {0x22});
    command(GDVC, {0x17});
    command(SDVC, {0x41, 0xAE, 0x32});
    command(WVCOM, {0x28});

    busy_wait();

  }

  void SSD1680::setup() {
    reset();

    command(SWR);
    busy_wait();

    command(DOC, {Y_START_L, Y_START_H, 0});
    //command(0x3A, {27}); // Dummy line period?
    //command(0x3B, {55}); // Gateline?

    // 0b100 == Swap X / Y
    // 0b010 == Y invert (ie: counts up)
    // 0b001 == X invert (ie counts up)
    command(DEM, {0b001}); // x+ y-
    command(SRX, {X_START, X_END});
    command(SRY, {Y_START_L, Y_START_H, Y_END_L, Y_END_H});
    //command(BWCTRL, {0x00});

    busy_wait();

  }

  void SSD1680::read(uint8_t reg, size_t len, uint8_t *data) {
    gpio_put(CS, 0);

    gpio_put(DC, 0); // command mode
    spi_write_blocking(spi, &reg, 1);

    if(len > 0) {
      gpio_put(DC, 1); // data mode
      gpio_set_function(SCK,  GPIO_FUNC_SIO);
      gpio_set_dir(SCK, GPIO_OUT);
      gpio_set_function(MOSI, GPIO_FUNC_SIO);
      gpio_set_dir(MOSI, GPIO_IN);
      for(auto i = 0u; i < len; i++) {
        int byte = i / 8;
        int bit = i % 8;
        gpio_put(SCK, true);
        bool value = gpio_get(MOSI);
        data[byte] |= value << (7-bit);
        gpio_put(SCK, false);
      }

      gpio_set_function(SCK,  GPIO_FUNC_SPI);
      gpio_set_function(MOSI, GPIO_FUNC_SPI);
    }

    gpio_put(CS, 1);
  }

  void SSD1680::command(uint8_t reg, size_t len, const uint8_t *data) {
    gpio_put(CS, 0);

    gpio_put(DC, 0); // command mode
    spi_write_blocking(spi, &reg, 1);

    if(len > 0) {
      gpio_put(DC, 1); // data mode
      spi_write_blocking(spi, (const uint8_t*)data, len);

    }

    gpio_put(CS, 1);

  }

  void SSD1680::data(size_t len, const uint8_t *data) {
    gpio_put(CS, 0);
    gpio_put(DC, 1); // data mode
    spi_write_blocking(spi, (const uint8_t*)data, len);
    gpio_put(CS, 1);
  }

  void SSD1680::data(std::initializer_list<uint8_t> values) {
    data(values.size(), (uint8_t *)values.begin());
  }

  void SSD1680::command(uint8_t reg, std::initializer_list<uint8_t> values) {
    command(reg, values.size(), (uint8_t *)values.begin());
  }

  void SSD1680::write_plane(uint8_t reg, uint8_t bit) {
    command(SRXC, {X_START});
    command(SRYC, {Y_START_L, Y_START_H});

    command(reg);
    memset(backbuffer, 0, sizeof(backbuffer));
    for(auto y = 0; y < HEIGHT; y++) {
      for(auto x = 0; x < WIDTH; x++) {
        uint bo_d = 7 - (y & 0b111);
        uint32_t fb_src = framebuffer[x + y * WIDTH];
        uint8_t src = ((fb_src & 0x00ff0000) >> 16) | ((fb_src & 0x0000ff00) >> 8) | ((fb_src & 0x000000ff));
        src = ~(src >> bit) & 0b1;
        backbuffer[(y + x * HEIGHT) / 8] |= (src << bo_d);
      }
    }
    data(sizeof(backbuffer), (const uint8_t*)backbuffer);
  }

  void SSD1680::activate(uint8_t sequence) {
    command(BTST);
    command(DUC2, {sequence});

    busy_wait();

    command(ADUS);

    if(blocking) {
      busy_wait();
    }
  }

  void SSD1680::full_update(uint8_t bw_bit, uint8_t sequence) {
    // Wait for any previous update to finish
    busy_wait();

    // Write the LUTs (~200us)
    write_luts();

    if(partial_pending) {
      command(BWCTRL, {0xC0}); // border back to its power-on default
      partial_pending = false;
    }

    write_plane(WRAM_R, 7);
    write_plane(WRAM_BW, bw_bit);

    // WRAM_R now holds a black/white copy of the new image to compare with.
    // Set before activating, since a Ctrl+C can interrupt the wait that follows.
    partial_base_valid = true;
    partial_count = 0;

    activate(sequence);
  }

  void SSD1680::update() {
    full_update(6, 0xC7);
  }

  bool SSD1680::partial_update(uint8_t passes, uint32_t full_every) {
    if(!partial_base_valid || (full_every > 0 && partial_count >= full_every)) {
      // Both planes from the same bit, so greys become black or white as they
      // will in the partial updates that follow. 0xC4 leaves the panel powered.
      full_update(7, 0xC4);
      return false;
    }

    busy_wait();

    if(partial_pending) {
      // The image from the last partial update is now on the panel, and still in
      // the backbuffer: make it the "previous" image. Done here, rather than
      // straight after that update, so that non-blocking mode works.
      command(SRXC, {X_START});
      command(SRYC, {Y_START_L, Y_START_H});
      command(WRAM_R);
      data(sizeof(backbuffer), (const uint8_t*)backbuffer);
    }

    write_luts(); // for the voltages: the waveform is replaced below
    write_plane(WRAM_BW, 7);

    uint8_t lut[sizeof(PARTIAL_LUT)];
    memcpy(lut, PARTIAL_LUT, sizeof(lut));
    lut[PARTIAL_LUT_REPEAT] = passes > 0 ? passes - 1 : 0;
    command(WLR, sizeof(lut), lut);
    command(BWCTRL, {0x80}); // hold the border steady

    partial_pending = true;
    partial_count++;

    // Display mode 2, leaving the panel powered. Powering off after a partial
    // update makes the unchanged pixels fade.
    activate(0xCC);
    return true;
  }
}
