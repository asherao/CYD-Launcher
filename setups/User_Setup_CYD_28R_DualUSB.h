// ============================================================================
// TFT_eSPI User_Setup.h  —  CYD 2.8" RESISTIVE, DUAL USB (and single-USB)
// Board: ESP32-2432S028R, 320x240, ILI9341, XPT2046 resistive touch
// HOW TO USE: copy this file over  Arduino/libraries/TFT_eSPI/User_Setup.h
// (rename it to User_Setup.h), then restart Arduino IDE.
// ============================================================================
#define USER_SETUP_INFO "CYD 2.8 Resistive DualUSB"

#define ILI9341_DRIVER

#define TFT_WIDTH  240
#define TFT_HEIGHT 320

#define TFT_BL   21
#define TFT_BACKLIGHT_ON HIGH

#define TFT_MISO 12
#define TFT_MOSI 13
#define TFT_SCLK 14
#define TFT_CS   15
#define TFT_DC    2
#define TFT_RST  -1        // display reset is tied to the board reset line

#define TOUCH_CS 33

// If red and blue look swapped on your panel and the in-app
// Menu > Colour order toggle is not enough, flip this to TFT_RGB.
// If colours look like a photo negative, use the in-app
// Menu > Invert colours toggle (it is saved) — or uncomment:
//#define TFT_INVERSION_ON
#define TFT_RGB_ORDER TFT_BGR

#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4
#define LOAD_FONT6
#define LOAD_FONT7
#define LOAD_FONT8
#define LOAD_GFXFF
#define SMOOTH_FONT

#define SPI_FREQUENCY       55000000
#define SPI_READ_FREQUENCY  20000000
#define SPI_TOUCH_FREQUENCY  2500000
