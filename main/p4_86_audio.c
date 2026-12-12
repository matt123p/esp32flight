#include "p4_86_audio.h"

#include <math.h>
#include "driver/gpio.h"
#include "driver/i2s_tdm.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define SAMPLE_RATE 16000
#define FRAMES_PER_BLOCK 160
#define TDM_SLOTS 4
#define SPEAKER_ENABLE_GPIO GPIO_NUM_53

static const char *TAG = "p4_86_audio";
static i2s_chan_handle_t s_tx;
static TaskHandle_t s_audio_task;

static esp_err_t codec_init(i2c_master_bus_handle_t bus)
{
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x18,
        .scl_speed_hz = 400000,
    };
    /* ES8311 settings from the working ESPHome preset: MCLK at 256fs,
     * 16 kHz, 16-bit Philips input, and a DAC volume of 60%. */
    static const uint8_t registers[][2] = {
        { 0x00, 0x1f }, { 0x00, 0x00 },                  /* Reset, slave mode */
        { 0x01, 0x3f }, { 0x02, 0x08 }, { 0x03, 0x10 }, /* MCLK and ADC clocks */
        { 0x04, 0x20 }, { 0x05, 0x00 }, { 0x06, 0x03 }, /* DAC and BCLK clocks */
        { 0x07, 0x00 }, { 0x08, 0xff },                  /* LRCLK divider */
        { 0x09, 0x0c }, { 0x0a, 0x0c },                  /* Serial word length */
        { 0x14, 0x1a }, { 0x16, 0x08 }, { 0x17, 0xc8 }, /* Analog input defaults */
        { 0x32, 0x99 },                                  /* DAC volume */
        { 0x0d, 0x01 }, { 0x0e, 0x02 }, { 0x12, 0x00 },
        { 0x13, 0x10 }, { 0x1c, 0x6a }, { 0x37, 0x08 },
        { 0x00, 0x80 },                                  /* Power on */
    };
    i2c_master_dev_handle_t codec;
    esp_err_t err = i2c_master_bus_add_device(bus, &config, &codec);
    if (err != ESP_OK) return err;

    for (size_t i = 0; i < sizeof(registers) / sizeof(registers[0]); i++) {
        err = i2c_master_transmit(codec, registers[i], sizeof(registers[i]), 50);
        if (err != ESP_OK) break;
    }
    i2c_master_bus_rm_device(codec);
    return err;
}

static void play_chime(void)
{
    static const unsigned frequencies[] = { 880, 1175 };
    int16_t pcm[FRAMES_PER_BLOCK][TDM_SLOTS] = { 0 };
    const int tone_frames = SAMPLE_RATE * 120 / 1000;
    const int fade_frames = SAMPLE_RATE * 10 / 1000;

    for (size_t note = 0; note < sizeof(frequencies) / sizeof(frequencies[0]); note++) {
        const float step = 6.2831853f * frequencies[note] / SAMPLE_RATE;
        for (int offset = 0; offset < tone_frames; offset += FRAMES_PER_BLOCK) {
            for (int i = 0; i < FRAMES_PER_BLOCK; i++) {
                const int frame = offset + i;
                int envelope = frame < tone_frames - frame ? frame : tone_frames - frame;
                if (envelope > fade_frames) envelope = fade_frames;
                int16_t sample = (int16_t)(sinf(step * frame) * 8000 * envelope / fade_frames);
                pcm[i][0] = sample;
                pcm[i][1] = sample;
            }
            size_t written;
            esp_err_t err = i2s_channel_write(s_tx, pcm, sizeof(pcm), &written, 100);
            if (err != ESP_OK || written != sizeof(pcm)) {
                ESP_LOGW(TAG, "chime playback interrupted: %s", esp_err_to_name(err));
                return;
            }
        }
    }
}

static void audio_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        play_chime();
    }
}

void p4_86_audio_notify(void)
{
    if (s_audio_task) xTaskNotifyGive(s_audio_task);
}

esp_err_t p4_86_audio_init(i2c_master_bus_handle_t bus)
{
    ESP_RETURN_ON_ERROR(gpio_set_direction(SPEAKER_ENABLE_GPIO, GPIO_MODE_OUTPUT), TAG, "speaker GPIO");
    ESP_RETURN_ON_ERROR(gpio_set_level(SPEAKER_ENABLE_GPIO, 0), TAG, "disable amplifier");
    ESP_RETURN_ON_ERROR(codec_init(bus), TAG, "ES8311");

    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = 6;
    channel.dma_frame_num = FRAMES_PER_BLOCK;
    channel.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&channel, &s_tx, NULL), TAG, "I2S allocation");

    /* Match the ESPHome test's four-slot bus. The DAC listens to slots 0 and 1. */
    const i2s_tdm_config_t config = {
        .clk_cfg = I2S_TDM_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
                    I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
        .gpio_cfg = {
            .mclk = GPIO_NUM_13,
            .bclk = GPIO_NUM_12,
            .ws = GPIO_NUM_10,
            .dout = GPIO_NUM_9,
            .din = I2S_GPIO_UNUSED,
        },
    };
    esp_err_t err = i2s_channel_init_tdm_mode(s_tx, &config);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    if (err == ESP_OK) {
        err = gpio_set_level(SPEAKER_ENABLE_GPIO, 1);
        if (err == ESP_OK &&
            xTaskCreate(audio_task, "alert_audio", 3072, NULL, 3, &s_audio_task) != pdPASS) {
            err = ESP_ERR_NO_MEM;
        }
        if (err == ESP_OK) return ESP_OK;
        gpio_set_level(SPEAKER_ENABLE_GPIO, 0);
        i2s_channel_disable(s_tx);
    }
    i2s_del_channel(s_tx);
    s_tx = NULL;
    return err;
}
