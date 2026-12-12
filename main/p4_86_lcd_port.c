#include "waveshare_rgb_lcd_port.h"
#include "p4_86_audio.h"

#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_ldo_regulator.h"
#include "esp_lcd_mipi_dsi.h"
#include "freertos/semphr.h"

#define BOARD_NAME "Waveshare ESP32-P4-86 Panel"
#define I2C_SPEED_HZ 400000
#define LCD_RESET_GPIO GPIO_NUM_27
#define TOUCH_RESET_GPIO GPIO_NUM_23
#define BACKLIGHT_GPIO GPIO_NUM_32
#define BACKLIGHT_CHANNEL LEDC_CHANNEL_0
#define BACKLIGHT_MAX_DUTY 4095

static const char *TAG = "p4_86";
static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_transfer_done;
static uint16_t s_touch_width = LVGL_PORT_H_RES;
static uint16_t s_touch_height = LVGL_PORT_V_RES;

/* ST7703 command data from ESPHome's WAVESHARE-P4-86-PANEL preset. */
#include "p4_86_panel_init.inc"

static void backlight_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_12_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 1000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    const ledc_channel_config_t channel = {
        .gpio_num = BACKLIGHT_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = BACKLIGHT_CHANNEL,
        .timer_sel = LEDC_TIMER_0,
        .flags.output_invert = true,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&channel));
    /* ESP-IDF's atomic duty update uses the LEDC fade service. */
    ESP_ERROR_CHECK(ledc_fade_func_install(0));
}

esp_err_t waveshare_rgb_lcd_bl_pct(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    /* The working ESPHome config uses 10–80% PWM when lit. */
    uint32_t duty = pct == 0 ? 0 : BACKLIGHT_MAX_DUTY * (1000 + 70 * pct) / 10000;
    return ledc_set_duty_and_update(LEDC_LOW_SPEED_MODE, BACKLIGHT_CHANNEL, duty, 0);
}

esp_err_t waveshare_rgb_lcd_bl_on(void) { return waveshare_rgb_lcd_bl_pct(100); }
esp_err_t waveshare_rgb_lcd_bl_off(void) { return waveshare_rgb_lcd_bl_pct(0); }
bool waveshare_rgb_lcd_bl_dimmable(void) { return true; }

static IRAM_ATTR bool transfer_done(esp_lcd_panel_handle_t panel,
                                   esp_lcd_dpi_panel_event_data_t *event, void *ctx)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)ctx, &woken);
    return woken == pdTRUE;
}

void tab5_lcd_wait_trans_done(void)
{
    /* A missing interrupt leaves DMA ownership uncertain. Never return a
     * potentially live buffer to LVGL, or wedge touch indefinitely. */
    ESP_ERROR_CHECK(xSemaphoreTake(s_transfer_done, pdMS_TO_TICKS(1000)) == pdTRUE
                    ? ESP_OK : ESP_ERR_TIMEOUT);
}

static void panel_init(void)
{
    static esp_ldo_channel_handle_t phy_ldo;
    const esp_ldo_channel_config_t ldo = { .chan_id = 3, .voltage_mv = 2500 };
    ESP_ERROR_CHECK(esp_ldo_acquire_channel(&ldo, &phy_ldo));

    const esp_lcd_dsi_bus_config_t dsi = {
        .bus_id = 0,
        .num_data_lanes = 2,
        .phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
        .lane_bit_rate_mbps = 480,
    };
    esp_lcd_dsi_bus_handle_t bus;
    ESP_ERROR_CHECK(esp_lcd_new_dsi_bus(&dsi, &bus));

    const esp_lcd_dbi_io_config_t dbi = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    esp_lcd_panel_io_handle_t io;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_dbi(bus, &dbi, &io));

    const esp_lcd_dpi_panel_config_t dpi = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = 38,
        .pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565,
        .num_fbs = 1,
        .video_timing = {
            .h_size = LVGL_PORT_H_RES,
            .v_size = LVGL_PORT_V_RES,
            .hsync_pulse_width = 20,
            .hsync_back_porch = 50,
            .hsync_front_porch = 50,
            .vsync_pulse_width = 4,
            .vsync_back_porch = 20,
            .vsync_front_porch = 20,
        },
        .flags.use_dma2d = true,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_dpi(bus, &dpi, &s_panel));

    ESP_ERROR_CHECK(gpio_set_direction(LCD_RESET_GPIO, GPIO_MODE_OUTPUT));
    ESP_ERROR_CHECK(gpio_set_level(LCD_RESET_GPIO, 1));
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_ERROR_CHECK(gpio_set_level(LCD_RESET_GPIO, 0));
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_ERROR_CHECK(gpio_set_level(LCD_RESET_GPIO, 1));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    vTaskDelay(pdMS_TO_TICKS(120));

    for (size_t i = 0; i < sizeof(panel_commands) / sizeof(panel_commands[0]); i++) {
        const panel_command_t *cmd = &panel_commands[i];
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, cmd->command, cmd->data, cmd->length));
        if (cmd->delay_ms) {
            vTaskDelay(pdMS_TO_TICKS(cmd->delay_ms));
        }
    }

    s_transfer_done = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(s_transfer_done ? ESP_OK : ESP_ERR_NO_MEM);
    const esp_lcd_dpi_panel_event_callbacks_t callbacks = {
        .on_color_trans_done = transfer_done,
    };
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_register_event_callbacks(s_panel, &callbacks, s_transfer_done));
}

static void touch_coordinates(esp_lcd_touch_handle_t touch, uint16_t *x, uint16_t *y,
                              uint16_t *strength, uint8_t *count, uint8_t capacity)
{
    for (uint8_t i = 0; i < *count; i++) {
        uint32_t px = (uint32_t)x[i] * LVGL_PORT_H_RES / s_touch_width;
        uint32_t py = (uint32_t)y[i] * LVGL_PORT_V_RES / s_touch_height;
        x[i] = px < LVGL_PORT_H_RES ? px : LVGL_PORT_H_RES - 1;
        y[i] = py < LVGL_PORT_V_RES ? py : LVGL_PORT_V_RES - 1;
    }
}

static esp_lcd_touch_handle_t touch_init(i2c_master_bus_handle_t bus)
{
    /* Match the ESPHome reset and settling time with no interrupt pin. */
    ESP_ERROR_CHECK(gpio_set_direction(TOUCH_RESET_GPIO, GPIO_MODE_OUTPUT));
    ESP_ERROR_CHECK(gpio_set_level(TOUCH_RESET_GPIO, 0));
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_ERROR_CHECK(gpio_set_level(TOUCH_RESET_GPIO, 1));
    vTaskDelay(pdMS_TO_TICKS(56));

    const esp_lcd_touch_config_t touch = {
        .x_max = LVGL_PORT_H_RES,
        .y_max = LVGL_PORT_V_RES,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
        .process_coordinates = touch_coordinates,
    };
    esp_lcd_panel_io_i2c_config_t config = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
    config.scl_speed_hz = I2C_SPEED_HZ;
    if (i2c_master_probe(bus, config.dev_addr, 50) != ESP_OK) {
        config.dev_addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP;
    }

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_touch_handle_t handle = NULL;
    esp_err_t err = esp_lcd_new_panel_io_i2c(bus, &config, &io);
    if (err == ESP_OK) {
        err = esp_lcd_touch_new_i2c_gt911(io, &touch, &handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GT911 init failed: %s", esp_err_to_name(err));
        if (io) esp_lcd_panel_io_del(io);
        return NULL;
    }

    /* Read the controller's configured coordinate range, as ESPHome does. */
    uint8_t dimensions[4];
    if (esp_lcd_panel_io_rx_param(io, 0x8048, dimensions, sizeof(dimensions)) == ESP_OK) {
        uint16_t width = dimensions[0] | (dimensions[1] << 8);
        uint16_t height = dimensions[2] | (dimensions[3] << 8);
        if (width && height) {
            s_touch_width = width;
            s_touch_height = height;
        }
    }
    return handle;
}

const char *waveshare_lcd_board_name(void) { return BOARD_NAME; }

void waveshare_lcd_get_res(int *width, int *height)
{
    *width = LVGL_PORT_H_RES;
    *height = LVGL_PORT_V_RES;
}

void *waveshare_lcd_get_fb(void)
{
    void *fb = NULL;
    if (s_panel) esp_lcd_dpi_panel_get_frame_buffer(s_panel, 1, &fb);
    return fb;
}

esp_err_t waveshare_esp32_s3_rgb_lcd_init(void)
{
    const i2c_master_bus_config_t config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = GPIO_NUM_7,
        .scl_io_num = GPIO_NUM_8,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    ESP_ERROR_CHECK(i2c_new_master_bus(&config, &bus));
    ESP_LOGI(TAG, "board: %s", BOARD_NAME);
    backlight_init();
    panel_init();
    esp_lcd_touch_handle_t touch = touch_init(bus);

    esp_err_t err = p4_86_audio_init(bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "speaker init failed: %s", esp_err_to_name(err));
    }
    return lvgl_port_init(s_panel, touch);
}
