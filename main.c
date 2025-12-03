#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/clocks.h"
#include "led_panel.h"

static mutex_t frame_buff_mtx;
static uint16_t frame_buf_a[MATRIX_WIDTH * MATRIX_HEIGHT * 3];
static uint16_t frame_buf_b[MATRIX_WIDTH * MATRIX_HEIGHT * 3];
static uint16_t *display_buf = frame_buf_a;  // used by display_routine()
static uint16_t *tmp_buf = frame_buf_b;      // used by painter_cb()

// Linearized framebuffer in core1 render order: {R_lo, G_lo, B_lo, R_hi, G_hi, B_hi} per pixel
static uint16_t linear_fb[(32 * 2) * 128 * 3];  // 2x32 lines * 128 pixels * 3 channels

#define STATIC_COLORS_DEMO (0U)
#define GIF_FILE_DEMO (1U)

#define DEMO_TYPE STATIC_COLORS_DEMO

#if DEMO_TYPE == GIF_FILE_DEMO
#include "minigif.h"
#include "gif.h"

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t pos;
} memfile_t;

static long _read_bytes_cb(void *f, uint8_t *val, size_t size)
{
    memfile_t *mem = (memfile_t *)f;
    if (mem->pos + size > mem->size) {
        size = mem->size - mem->pos; // Clamp read to available bytes
    }

    memcpy(val, mem->data + mem->pos, size);
    mem->pos += size;
    return size;
}

static long _lseek_cb(void *f, long off, int seek)
{
    memfile_t *mem = (memfile_t *)f;

    size_t new_pos = 0;
    switch (seek) {
        case SEEK_SET:
            new_pos = off;
            break;
        case SEEK_CUR:
            new_pos = mem->pos + off;
            break;
        case SEEK_END:
            new_pos = mem->size + off;
            break;
        default:
            return -1;
    }

    if (new_pos > mem->size) {
        return -1;
    }
    
    mem->pos = new_pos;
    return (long)mem->pos;
}

static void _painter_cb(uint16_t x, uint16_t y, gif_rgb_t rgb, void *user_data) {
    size_t idx = (y * MATRIX_WIDTH + x) * 3;
    tmp_buf[idx + 0] = rgb.r << 6;
    tmp_buf[idx + 1] = rgb.g << 6;
    tmp_buf[idx + 2] = rgb.b << 6;
}
#endif // DEMO_TYPE == GIF_FILE_DEMO

static void core1_entry() {
    dp3364_init();
    
    while (1) {
        mutex_enter_blocking(&frame_buff_mtx);

        dp3364_vsync();
        uint16_t *linear = linear_fb;
        
        for (uint line = 0; line < 32; line++) {
            // Linear sequential read through pre-organized pixels
            for (uint x = 0; x < MATRIX_WIDTH; x++) {
                uint16_t rgb_lo[3] = { linear[0], linear[1], linear[2] };
                uint16_t rgb_hi[3] = { linear[3], linear[4], linear[5] };
                bool latch = ((x + 1) % CHAINED_DP3364_NUM) == 0;  // Latch after each driver chip

                dp3364_panel_draw(rgb_lo, rgb_hi, latch);
                linear += 6;
            }
            led_panel_advance_row(line);

            const uint clk_cycles_per_line = (2 * (0x0 + 1) + 2 * (0x8 + 1) + 4 * (0x7f + 1)) / (0b010 + 1);
            
            for (uint i = 0; i < (clk_cycles_per_line/8 + 1); i++) {
                clock_pulse();
            }
        }
        mutex_exit(&frame_buff_mtx);
    }
}

static uint32_t get_time_ms() {
    return to_ms_since_boot(get_absolute_time());
}

int main() {
    set_sys_clock_hz(240 * MHZ, true);
    stdio_init_all();

    // init pins 0..13 as outputs
    const uint32_t init_mask = 0x3FFF;
    gpio_init_mask(init_mask);
    gpio_set_dir_out_masked(init_mask);
    gpio_put_masked(init_mask, 0);

    for (uint i = 0; i <= 13; i++) {
        gpio_set_drive_strength(i, GPIO_DRIVE_STRENGTH_12MA);
        gpio_set_slew_rate(i, GPIO_SLEW_RATE_FAST);
    }

    memset(frame_buf_a, 0, sizeof(frame_buf_a));
    memset(frame_buf_b, 0, sizeof(frame_buf_b));
    mutex_init(&frame_buff_mtx);

#if DEMO_TYPE == GIF_FILE_DEMO
static memfile_t gif_mem = {
    .data = gif_file,
        .size = sizeof(gif_file),
        .pos = 0
    };

    static uint8_t gif_buf[sizeof(gif_t)];

    gif_cb_t gif_cb = {
        .read = _read_bytes_cb,
        .lseek = _lseek_cb,
        .painter = _painter_cb,
        .user_data = NULL,
    };

    gif_handle_t gif = minigif_init(gif_buf, &gif_mem, gif_cb);
    assert(gif != NULL);
#else
    for (size_t i = 0; i < MATRIX_WIDTH * MATRIX_HEIGHT; i++) {
        size_t idx = i * 3;
        switch ((i / MATRIX_WIDTH) % 3) {
            case 0:
                frame_buf_a[idx + 0] = 0xff << 6; // R
                frame_buf_a[idx + 1] = 0;   // G
                frame_buf_a[idx + 2] = 0;   // B
                break;
            case 1:
                frame_buf_a[idx + 0] = 0;   // R
                frame_buf_a[idx + 1] = 0xff << 6; // G
                frame_buf_a[idx + 2] = 0;   // B
                break;
            case 2:
                frame_buf_a[idx + 0] = 0;   // R
                frame_buf_a[idx + 1] = 0;   // G
                frame_buf_a[idx + 2] = 0xff << 6; // B
                break;
        }
    }
#endif // DEMO_TYPE == GIF_FILE_DEMO

    // Pre-linearize the framebuffer for fast sequential core1 access
    uint16_t *linear = linear_fb;
    for (uint line = 0; line < 32; line++) {
        for (uint col = 0; col < 16; col++) { // column within driver chip
            for (uint ch = 1; ch <= CHAINED_DP3364_NUM; ch++) { // throughout each driver chip
                uint8_t x = ((ch - 1) * 16) + col;   // global X (0..127)

                // low half (line)
                size_t idx_lo = (line * MATRIX_WIDTH + x) * 3;
                linear[0] = display_buf[idx_lo + 0];
                linear[1] = display_buf[idx_lo + 1];
                linear[2] = display_buf[idx_lo + 2];

                // high half (line + 32)
                size_t idx_hi = ((line + 32) * MATRIX_WIDTH + x) * 3;
                linear[3] = display_buf[idx_hi + 0];
                linear[4] = display_buf[idx_hi + 1];
                linear[5] = display_buf[idx_hi + 2];

                linear += 6;
            }
        }
    }
    
    static uint32_t core1_stack[256];
    multicore_launch_core1_with_stack(core1_entry, core1_stack, 1024);

    while (1) {
#if DEMO_TYPE == GIF_FILE_DEMO
        uint32_t t0 = get_time_ms();

        gif_status_t ret = minigif_render_frame(gif);
        // assert(ret != GIF_STATUS_ERROR);

        if (ret == GIF_STATUS_GIF_END) {
            minigif_rewind(gif);
            minigif_render_frame(gif);
        }

        mutex_enter_blocking(&frame_buff_mtx);
        uint16_t *old = display_buf;
        display_buf = tmp_buf;
        tmp_buf = old;
        mutex_exit(&frame_buff_mtx);

        uint32_t t1 = get_time_ms();
        uint32_t delta = t1 - t0;
        uint32_t gif_delay_ms = minigif_get_frame_delay(gif) * 10;
        uint32_t task_delay_ms = gif_delay_ms > delta ? gif_delay_ms - delta : 1;
        
        busy_wait_ms(task_delay_ms);
#endif // DEMO_TYPE == GIF_FILE_DEMO
    }

    return 0;
}
