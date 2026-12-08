/*
 * ESP32-C6 I2S bit-rate test for a channel3 port.
 *
 * Question being answered: can the C6 push a continuous, gapless 1-bit
 * stream out of a GPIO at 80 Mbit/s (what the ESP8266 channel3 code uses),
 * or does it top out at 40 Mbit/s?
 *
 * How it works:
 *   - The I2S driver is set up at a rate it considers legal (20 Mbit/s).
 *   - Before the channel starts, the MCLK and BCLK dividers are overwritten
 *     directly, bypassing the driver's limits, to reach 40 or 80 Mbit/s.
 *   - The whole DMA ring is preloaded once with a pattern whose period divides
 *     the ring length. With auto-clear off the DMA keeps cycling the same
 *     descriptors forever, so the output is continuous with zero CPU load.
 *     Any gap or stall in the stream shows up as a phase jump.
 *
 * Press BOOT (GPIO9), or use the web page, to step to the next test. Each
 * step is logged on the console with the clock settings and what to look for.
 *
 * Wi-Fi: the board also runs a SoftAP with a throughput endpoint (see
 * wifi_test.c), so Wi-Fi can be measured with the transmitter off (step 1)
 * and at each rate. On the ESP8266 the transmitter's own spurs made Wi-Fi
 * slow or unusable (cnlohr/channel3 issues #9 and #27).
 *
 * Pins:
 *   DATA_GPIO  - the bitstream (attach the antenna / scope / SDR here)
 *   BCLK_GPIO  - the I2S bit clock, so a scope can read the actual rate
 *                (set to -1 to leave it off; it radiates too)
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "hal/i2s_ll.h"
#include "soc/i2s_struct.h"
#include "esp_log.h"
#include "esp_check.h"
#include "wifi_test.h"

#define DATA_GPIO       2
#define BCLK_GPIO       3
#define BUTTON_GPIO     9      /* BOOT button on DevKitC-1 */

#define SRC_CLK_HZ      160000000u   /* I2S_CLK_SRC_PLL_160M */
#define CARRIER_HZ      61250000u    /* NTSC channel 3 video carrier */

/* DMA ring: DESC_NUM descriptors x FRAME_NUM stereo 32-bit frames (8 bytes). */
#define DESC_NUM        6
#define FRAME_NUM       500
#define RING_BYTES      (DESC_NUM * FRAME_NUM * 8)
#define RING_BITS       (RING_BYTES * 8)

static const char *TAG = "c6rate";

typedef enum { PAT_OFF, PAT_CARRIER, PAT_SQUARE, PAT_KEYED } pattern_t;

typedef struct {
    uint32_t mclk_div;   /* MCLK = 160 MHz / mclk_div (integer only) */
    uint32_t bclk_div;   /* BCLK = MCLK / bclk_div = bit rate */
    pattern_t pattern;
    const char *note;
} test_step_t;

/*
 * The driver refuses anything with mclk_div < 2. bclk_div 1 writes 0 to the
 * register, which the TRM may not allow. Those steps are the actual
 * experiment: if the measured BCLK doesn't match, that combination doesn't work.
 */
static const test_step_t steps[] = {
    { 0, 0, PAT_OFF,     "Transmitter off. Wi-Fi baseline: measure throughput and ping here first." },
    { 2, 4, PAT_SQUARE,  "20 Mbps baseline (driver-legal). Square: expect 10 MHz on DATA, 20 MHz on BCLK." },
    { 2, 2, PAT_SQUARE,  "40 Mbps, mclk_div 2 / bclk_div 2. Expect 20 MHz square, 40 MHz BCLK." },
    { 1, 2, PAT_SQUARE,  "80 Mbps via mclk_div 1 (out of driver spec). Expect 40 MHz square, 80 MHz BCLK." },
    { 2, 1, PAT_SQUARE,  "80 Mbps via bclk_div 1 (out of driver spec). Expect 40 MHz square, 80 MHz BCLK." },
    { 2, 2, PAT_CARRIER, "40 Mbps carrier: 18.75 MHz baseband -> image at 61.25 MHz (ch3 video). Check on SDR." },
    { 1, 2, PAT_CARRIER, "80 Mbps carrier via mclk_div 1: image at 61.25 MHz should be ~14 dB stronger than at 40." },
    { 2, 1, PAT_CARRIER, "80 Mbps carrier via bclk_div 1." },
    { 2, 2, PAT_KEYED,   "40 Mbps carrier keyed on/off per ring pass. On an SDR waterfall the on/off bands must be evenly spaced; uneven = DMA gaps." },
    { 1, 2, PAT_KEYED,   "80 Mbps keyed (mclk_div 1)." },
    { 2, 1, PAT_KEYED,   "80 Mbps keyed (bclk_div 1)." },
};
#define NUM_STEPS (sizeof(steps) / sizeof(steps[0]))

static i2s_chan_handle_t tx_chan;
static volatile size_t cur_step;

size_t step_count(void) { return NUM_STEPS; }
size_t step_current(void) { return cur_step; }
const char *step_describe(size_t idx) { return idx < NUM_STEPS ? steps[idx].note : ""; }
static uint8_t ring[RING_BYTES];

/* Bits go out MSB first within each 32-bit word, words in memory order. */
static inline void put_bit(uint32_t *words, uint32_t n, int bit)
{
    if (bit) {
        words[n >> 5] |= 0x80000000u >> (n & 31);
    }
}

/* Fold a carrier frequency into the first Nyquist zone of the given bit rate. */
static uint32_t baseband_hz(uint32_t carrier, uint32_t fs)
{
    uint32_t f = carrier % fs;
    return (f > fs / 2) ? fs - f : f;
}

static void fill_pattern(pattern_t pat, uint32_t bitrate)
{
    uint32_t *w = (uint32_t *)ring;
    memset(ring, 0, sizeof(ring));

    if (pat == PAT_SQUARE) {
        for (uint32_t n = 0; n < RING_BITS; n++) {
            put_bit(w, n, n & 1);
        }
        return;
    }

    uint32_t fbb = baseband_hz(CARRIER_HZ, bitrate);
    /* The ring repeats with no seam only if it holds a whole number of cycles. */
    uint64_t cyc_num = (uint64_t)RING_BITS * fbb;
    if (cyc_num % bitrate) {
        ESP_LOGW(TAG, "ring is not a whole number of carrier cycles: expect a seam every %u bits", RING_BITS);
    }
    ESP_LOGI(TAG, "baseband %.3f MHz at %.1f Mbps", fbb / 1e6, bitrate / 1e6);

    /* Use an exact integer phase accumulator so the waveform is periodic. */
    for (uint32_t n = 0; n < RING_BITS; n++) {
        if (pat == PAT_KEYED && n >= RING_BITS / 2) {
            /* second half of the ring: carrier off (alternating bits push
             * the energy up to fs/2, well away from the carrier image) */
            put_bit(w, n, n & 1);
            continue;
        }
        uint64_t ph = ((uint64_t)n * fbb) % bitrate;        /* phase in [0, fs) */
        double c = cos(2.0 * M_PI * (double)ph / (double)bitrate);
        put_bit(w, n, c >= 0.0);
    }
}

static void apply_dividers(uint32_t mclk_div, uint32_t bclk_div)
{
    i2s_dev_t *hw = &I2S0;
    /* integer divider, fractional part off (x=0, y=1, z=0, yn1=0 is the reset value) */
    i2s_ll_tx_set_raw_clk_div(hw, mclk_div, 0, 1, 0, 0);
    i2s_ll_tx_set_bck_div_num(hw, bclk_div);
}

static esp_err_t start_step(const test_step_t *s)
{
    if (tx_chan) {
        i2s_channel_disable(tx_chan);
        i2s_del_channel(tx_chan);
        tx_chan = NULL;
    }
    if (s->pattern == PAT_OFF) {
        /* hold the RF pin low so it isn't floating as an antenna */
        gpio_reset_pin(DATA_GPIO);
        gpio_set_direction(DATA_GPIO, GPIO_MODE_OUTPUT);
        gpio_set_level(DATA_GPIO, 0);
        ESP_LOGI(TAG, "%s", s->note);
        return ESP_OK;
    }

    uint32_t bitrate = SRC_CLK_HZ / s->mclk_div / s->bclk_div;

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = DESC_NUM;
    chan_cfg.dma_frame_num = FRAME_NUM;
    chan_cfg.auto_clear_after_cb = false;
    chan_cfg.auto_clear_before_cb = false;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx_chan, NULL), TAG, "new channel");

    /* 20 Mbps the driver will accept: 312500 Hz * 64 bits per frame,
     * MCLK = 312500 * 256 = 80 MHz (div 2), BCLK div 4. Overridden below. */
    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = 312500,
            .clk_src = I2S_CLK_SRC_PLL_160M,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = BCLK_GPIO,
            .ws = I2S_GPIO_UNUSED,
            .dout = DATA_GPIO,
            .din = I2S_GPIO_UNUSED,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx_chan, &std_cfg), TAG, "init std");

    fill_pattern(s->pattern, bitrate);
    size_t loaded = 0;
    ESP_RETURN_ON_ERROR(i2s_channel_preload_data(tx_chan, ring, sizeof(ring), &loaded), TAG, "preload");
    if (loaded != sizeof(ring)) {
        ESP_LOGW(TAG, "preloaded %u of %u bytes", (unsigned)loaded, (unsigned)sizeof(ring));
    }

    apply_dividers(s->mclk_div, s->bclk_div);
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx_chan), TAG, "enable");

    /* Drive the pins as hard as possible; it's the RF output. */
    gpio_set_drive_capability(DATA_GPIO, GPIO_DRIVE_CAP_3);
    if (BCLK_GPIO >= 0) {
        gpio_set_drive_capability(BCLK_GPIO, GPIO_DRIVE_CAP_3);
    }

    ESP_LOGI(TAG, "MCLK div %lu, BCLK div %lu -> nominal %.1f Mbps",
             (unsigned long)s->mclk_div, (unsigned long)s->bclk_div, bitrate / 1e6);
    ESP_LOGI(TAG, "%s", s->note);
    return ESP_OK;
}

void app_main(void)
{
    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&btn);

    QueueHandle_t step_q = xQueueCreate(4, sizeof(size_t));
    wifi_test_start(step_q);

    ESP_LOGI(TAG, "DATA on GPIO%d, BCLK on GPIO%d. Press BOOT or use the web page to advance.",
             DATA_GPIO, BCLK_GPIO);

    size_t idx = 0;
    for (;;) {
        cur_step = idx;
        ESP_LOGI(TAG, "---- step %u/%u ----", (unsigned)(idx + 1), (unsigned)NUM_STEPS);
        if (start_step(&steps[idx]) != ESP_OK) {
            ESP_LOGE(TAG, "step failed to start");
        }

        /* wait for a button press (debounced) or a request from the web page */
        for (;;) {
            size_t req;
            if (xQueueReceive(step_q, &req, pdMS_TO_TICKS(20)) == pdTRUE) {
                idx = req % NUM_STEPS;
                break;
            }
            if (gpio_get_level(BUTTON_GPIO) == 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
                while (gpio_get_level(BUTTON_GPIO) == 0) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                idx = (idx + 1) % NUM_STEPS;
                break;
            }
        }
    }
}
