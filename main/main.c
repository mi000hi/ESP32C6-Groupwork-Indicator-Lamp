/* =====================================================================
 * ESP32-C6 SuperMini - 8x8 WS2812B matrix + onboard RGB
 *
 * MODE 1 - Normal (default)
 *   GPIO 9 (BOOT button): short press cycles colour.
 *   Brightness starts at BRIGHTNESS_MIN and ramps to BRIGHTNESS_MAX
 *   over RAMP_TIME_MS (10 s) after every colour change and on boot.
 *
 * MODE 2 - Flash
 *   LEDs strobe ON/OFF at full brightness.
 *   Rate ramps from 1 Hz to 10 Hz over FLASH_ACCEL_MS (60 s).
 *
 * RESET (EN) button toggles between modes.
 *   On ESP32-C6 the EN pin causes POWERON_RESET and clears LP SRAM,
 *   so every boot toggles the mode via NVS. First boot starts in Mode 1.
 *
 * NVS stores: colour index, current mode.
 * ===================================================================== */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "led_strip.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"

/* ---- Hardware ------------------------------------------------------- */
#define LED_GPIO          0
#define NUM_LEDS          64
#define MATRIX_W          8
#define BOOT_BTN_GPIO     9
#define ONBOARD_LED_GPIO  8

/* ---- Brightness (0-255, 64 ~= 25%, safe on USB) -------------------- */
#define BRIGHTNESS_MAX    64
#define BRIGHTNESS_MIN     1

/* ---- Mode 1: brightness ramp --------------------------------------- */
#define RAMP_TIME_MS   300000
#define RAMP_STEP_MS      20

/* ---- Mode 1: button debounce --------------------------------------- */
#define DEBOUNCE_MS       50

/* ---- Mode 2: flash ------------------------------------------------- */
#define FLASH_ACCEL_MS   180000   /* 60 s ramp                   */
#define FLASH_HALF_START   1500   /* 1 Hz  half-period = 500 ms  */
#define FLASH_HALF_END      50   /* 10 Hz half-period =  50 ms  */
#define FLASH_FADE_STEPS    50   /* steps per fade-in or out     */

/* ---- Snake wipe ---------------------------------------------------- */
#define SNAKE_STEP_MS     12

static const char *TAG = "led_matrix";

static const uint8_t color_table[][3] = {
    {255,   0,   0},   /* Red     */
    {255, 128,   0},   /* Orange  */
    {255, 255,   0},   /* Yellow  */
    {  0, 255,   0},   /* Green   */
    {  0, 255, 255},   /* Cyan    */
    {  0,   0, 255},   /* Blue    */
    {128,   0, 255},   /* Violet  */
    {255,   0, 255},   /* Magenta */
    {255, 255, 255},   /* White   */
    {  0,   0,   0},   /* Off     */
};

#define NUM_COLORS        (sizeof(color_table) / sizeof(color_table[0]))
#define COLOR_IDX_RAINBOW ((int)NUM_COLORS)
#define TOTAL_COLORS      ((int)NUM_COLORS + 1)

/* ---- Runtime state ------------------------------------------------- */
static led_strip_handle_t s_strip;
static led_strip_handle_t s_onboard;
static SemaphoreHandle_t  s_btn_sem;

static int     s_color_idx      = 0;
static int     s_brightness     = BRIGHTNESS_MIN;
static bool    s_flash_mode     = false;
static bool    s_nvs_has_init   = false;  /* true after first successful save */
static uint8_t s_pixels[NUM_LEDS][3];

/* ==================================================================== */
/* NVS                                                                   */
/* ==================================================================== */

static void nvs_init(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
}

static void nvs_save(void)
{
    nvs_handle_t h;
    if (nvs_open("led", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "init",  1);
    nvs_set_i32(h, "color", (int32_t)s_color_idx);
    nvs_set_i32(h, "mode",  (int32_t)s_flash_mode);
    nvs_commit(h);
    nvs_close(h);
}

static void nvs_load(void)
{
    nvs_handle_t h;
    if (nvs_open("led", NVS_READONLY, &h) != ESP_OK) return;
    int32_t v;
    if (nvs_get_i32(h, "init",  &v) == ESP_OK) s_nvs_has_init = (v != 0);
    if (nvs_get_i32(h, "color", &v) == ESP_OK) s_color_idx  = (int)v;
    if (nvs_get_i32(h, "mode",  &v) == ESP_OK) s_flash_mode = (bool)v;
    nvs_close(h);
}

/* ==================================================================== */
/* ISR                                                                   */
/* ==================================================================== */

static void IRAM_ATTR btn_isr_handler(void *arg)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_btn_sem, &woken);
    if (woken) portYIELD_FROM_ISR();
}

/* ==================================================================== */
/* LED helpers                                                           */
/* ==================================================================== */

static int snake_to_led(int pos)
{
    int row = pos / MATRIX_W;
    int col = pos % MATRIX_W;
    return (row % 2 == 0) ? (row * MATRIX_W + col)
                          : (row * MATRIX_W + (MATRIX_W - 1 - col));
}

static void hue_to_rgb(uint8_t hue, uint8_t *r, uint8_t *g, uint8_t *b)
{
    uint8_t region = hue / 43;
    uint8_t rem    = (uint8_t)((hue - region * 43) * 6);
    switch (region) {
        case 0: *r=255;    *g=rem;    *b=0;      break;
        case 1: *r=255-rem;*g=255;    *b=0;      break;
        case 2: *r=0;      *g=255;    *b=rem;    break;
        case 3: *r=0;      *g=255-rem;*b=255;    break;
        case 4: *r=rem;    *g=0;      *b=255;    break;
        default:*r=255;    *g=0;      *b=255-rem;break;
    }
}

static void fill_target(int idx, uint8_t target[NUM_LEDS][3])
{
    if (idx == COLOR_IDX_RAINBOW) {
        for (int i = 0; i < NUM_LEDS; i++) {
            uint8_t hue = (uint8_t)((i * 255) / NUM_LEDS);
            hue_to_rgb(hue, &target[i][0], &target[i][1], &target[i][2]);
        }
    } else {
        const uint8_t *c = color_table[idx];
        for (int i = 0; i < NUM_LEDS; i++) {
            target[i][0] = c[0]; target[i][1] = c[1]; target[i][2] = c[2];
        }
    }
}

static void push_at(int bri)
{
    for (int i = 0; i < NUM_LEDS; i++) {
        led_strip_set_pixel(s_strip, i,
            (uint8_t)((s_pixels[i][0] * bri) / 255),
            (uint8_t)((s_pixels[i][1] * bri) / 255),
            (uint8_t)((s_pixels[i][2] * bri) / 255));
    }
    led_strip_refresh(s_strip);
}

static void push(void) { push_at(s_brightness); }
static void off(void)  { push_at(0); }

/* Set onboard LED to an explicit colour (independent of matrix). */
static void set_onboard(uint8_t r, uint8_t g, uint8_t b)
{
    led_strip_set_pixel(s_onboard, 0, r, g, b);
    led_strip_refresh(s_onboard);
}

/* Snake wipe. Returns true if interrupted by button press. */
static bool snake_to(int new_idx)
{
    uint8_t target[NUM_LEDS][3];
    fill_target(new_idx, target);
    for (int pos = 0; pos < NUM_LEDS; pos++) {
        if (xSemaphoreTake(s_btn_sem, 0) == pdTRUE) {
            for (int p = pos; p < NUM_LEDS; p++) {
                int l = snake_to_led(p);
                s_pixels[l][0] = target[l][0];
                s_pixels[l][1] = target[l][1];
                s_pixels[l][2] = target[l][2];
            }
            push();
            xSemaphoreGive(s_btn_sem);
            return true;
        }
        int led = snake_to_led(pos);
        s_pixels[led][0] = target[led][0];
        s_pixels[led][1] = target[led][1];
        s_pixels[led][2] = target[led][2];
        push();
        vTaskDelay(pdMS_TO_TICKS(SNAKE_STEP_MS));
    }
    return false;
}

/* Brightness ramp MIN->MAX. Returns true if interrupted by button press. */
static bool ramp_brightness(void)
{
    int steps = RAMP_TIME_MS / RAMP_STEP_MS;
    for (int step = 0; step <= steps; step++) {
        if (xSemaphoreTake(s_btn_sem, 0) == pdTRUE) {
            xSemaphoreGive(s_btn_sem);
            return true;
        }
        s_brightness = BRIGHTNESS_MIN +
                       ((BRIGHTNESS_MAX - BRIGHTNESS_MIN) * step) / steps;
        push();
        vTaskDelay(pdMS_TO_TICKS(RAMP_STEP_MS));
    }
    s_brightness = BRIGHTNESS_MAX;
    return false;
}

/* ==================================================================== */
/* Mode 2 - flash task                                                   */
/* ==================================================================== */

static void flash_task(void *arg)
{
    ESP_LOGI(TAG, "Mode 2: flash on (1Hz->10Hz over 60s)");
    TickType_t t0 = xTaskGetTickCount();

    while (s_flash_mode) {
        uint32_t elapsed = (uint32_t)((xTaskGetTickCount() - t0)
                                      * portTICK_PERIOD_MS);
        uint32_t half_ms = (elapsed >= FLASH_ACCEL_MS)
            ? FLASH_HALF_END
            : FLASH_HALF_START - (uint32_t)(
                (uint64_t)(FLASH_HALF_START - FLASH_HALF_END)
                * elapsed / FLASH_ACCEL_MS);

        uint32_t step_ms = half_ms / FLASH_FADE_STEPS;
        if (step_ms < 1) step_ms = 1;

        /* Fade in: 0 -> BRIGHTNESS_MAX */
        for (int i = 0; i <= FLASH_FADE_STEPS && s_flash_mode; i++) {
            int bri = (BRIGHTNESS_MAX * i) / FLASH_FADE_STEPS;
            push_at(bri);
            set_onboard((uint8_t)bri, 0, 0);
            vTaskDelay(pdMS_TO_TICKS(step_ms));
        }

        /* Fade out: BRIGHTNESS_MAX -> 0 */
        for (int i = FLASH_FADE_STEPS; i >= 0 && s_flash_mode; i--) {
            int bri = (BRIGHTNESS_MAX * i) / FLASH_FADE_STEPS;
            push_at(bri);
            set_onboard((uint8_t)bri, 0, 0);
            vTaskDelay(pdMS_TO_TICKS(step_ms));
        }
    }

    /* Restore display when flash mode exits */
    push();
    set_onboard(0, BRIGHTNESS_MAX, 0);  /* back to Mode 1 green */
    ESP_LOGI(TAG, "Mode 2: flash off");
    vTaskDelete(NULL);
}

/* ==================================================================== */
/* Button task (Mode 1 only - cycles colour)                            */
/* ==================================================================== */

static void btn_task(void *arg)
{
    while (1) {
        xSemaphoreTake(s_btn_sem, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        if (gpio_get_level(BOOT_BTN_GPIO) != 0) continue;

        /* Wait for release */
        while (gpio_get_level(BOOT_BTN_GPIO) == 0)
            vTaskDelay(pdMS_TO_TICKS(5));
        while (xSemaphoreTake(s_btn_sem, 0) == pdTRUE) {}

        /* Cycle colour */
        s_color_idx = (s_color_idx + 1) % TOTAL_COLORS;
        ESP_LOGI(TAG, "Color -> %d", s_color_idx);
        s_brightness = BRIGHTNESS_MIN;
        nvs_save();

        if (snake_to(s_color_idx)) continue;
        ramp_brightness();
    }
}

/* ==================================================================== */
/* app_main                                                              */
/* ==================================================================== */

void app_main(void)
{
    /* On ESP32-C6, EN pin causes POWERON_RESET which also clears LP SRAM.
     * We cannot distinguish EN press from cold boot at the hardware level.
     * Strategy: every boot toggles the mode (saved in NVS).
     * The very first boot (no NVS 'init' key) starts in Mode 1 without toggling. */
    nvs_init();
    nvs_load();

    if (s_nvs_has_init) {
        /* EN/RESET was pressed (or power cycled) — toggle mode */
        s_flash_mode = !s_flash_mode;
        ESP_LOGI(TAG, "Reset -> mode %s", s_flash_mode ? "FLASH" : "NORMAL");
    } else {
        /* First boot after flashing — start in Mode 1 */
        s_flash_mode = false;
        ESP_LOGI(TAG, "First boot -> Mode 1");
    }
    nvs_save();

    /* LED matrix (GPIO 0, 64 LEDs, RMT) */
    led_strip_config_t strip_cfg = {
        .strip_gpio_num   = LED_GPIO,
        .max_leds         = NUM_LEDS,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
        .led_model        = LED_MODEL_WS2812,
        .flags.invert_out = false,
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src        = RMT_CLK_SRC_DEFAULT,
        .resolution_hz  = 10 * 1000 * 1000,
        .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip));

    /* Onboard LED (GPIO 8, 1 LED, RMT) */
    led_strip_config_t ob_cfg = {
        .strip_gpio_num   = ONBOARD_LED_GPIO,
        .max_leds         = 1,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
        .led_model        = LED_MODEL_WS2812,
        .flags.invert_out = false,
    };
    led_strip_rmt_config_t ob_rmt = {
        .clk_src        = RMT_CLK_SRC_DEFAULT,
        .resolution_hz  = 10 * 1000 * 1000,
        .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&ob_cfg, &ob_rmt, &s_onboard));

    led_strip_clear(s_strip);
    led_strip_clear(s_onboard);

    /* Onboard LED: green = Mode 1, red = Mode 2 (flash) */
    if (s_flash_mode) {
        set_onboard(BRIGHTNESS_MAX, 0, 0);
    } else {
        set_onboard(0, BRIGHTNESS_MAX, 0);
    }

    /* Populate pixel buffer with saved colour */
    fill_target(s_color_idx, s_pixels);

    /* GPIO 9 - BOOT button */
    gpio_config_t btn_cfg = {
        .pin_bit_mask  = (1ULL << BOOT_BTN_GPIO),
        .mode          = GPIO_MODE_INPUT,
        .pull_up_en    = GPIO_PULLUP_ENABLE,
        .pull_down_en  = GPIO_PULLDOWN_DISABLE,
        .intr_type     = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&btn_cfg));

    s_btn_sem = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(BOOT_BTN_GPIO, btn_isr_handler, NULL));

    if (s_flash_mode) {
        /* Mode 2: start flash task, no brightness ramp */
        s_brightness = BRIGHTNESS_MAX;
        push();
        xTaskCreate(flash_task, "flash", 2048, NULL, 10, NULL);
    } else {
        /* Mode 1: start at low brightness, ramp up, then handle buttons */
        s_brightness = BRIGHTNESS_MIN;
        push();
        xTaskCreate(btn_task, "btn", 4096, NULL, 10, NULL);
        ramp_brightness();
    }

    /* In Mode 1 btn_task drives further interaction.
     * In Mode 2 pressing RESET again will toggle back via ESP_RST_EXT. */
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
}
