// Circle with a Line on the Waveshare ESP32-S3-Touch-AMOLED-1.8: connects the game to
// the board's touch controller, display, side buttons and speaker.
//
// Buttons:  BOOT, short press        next unlocked puzzle
//           PWR, short press         previous puzzle
//           either, held for 3 s     power off
//           either, held for 1 s     power on (while off)
//           both, held for 3 s       reset progress to puzzle 1

#include "audio.h"
#include "board.h"
#include "display.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "game.h"
#include "levels.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "puzzle_cache.h"
#include "sound.h"

static const char *TAG = "circle";

#define CO5300_COLUMN_OFFSET 16  // the V2 panel starts 16 columns into the controller's memory
#define POWER_OFF_MS 3000        // holding either button for 3 s switches the board off
#define POWER_ON_MS 1000         // holding either button for 1 s switches the board back on
#define RESET_HOLD_MS 3000       // holding both buttons together for 3 s resets to puzzle 1
#define BRIGHTNESS_ACTIVE 200
#define BRIGHTNESS_DIM 25
#define FADE_IN_MS 650           // how long a new puzzle takes to light up from black
#define IDLE_DIM_MS 30000        // dim the screen after 30 s without touch or button input

_Static_assert(GAME_SCREEN_WIDTH == BOARD_LCD_WIDTH && GAME_SCREEN_HEIGHT == BOARD_LCD_HEIGHT,
               "the game is laid out for this board's screen");

typedef struct {
    board_button_t button;
    bool down;       // debounced state
    bool last_read;  // previous raw reading
    bool long_sent;  // a hold or combo already consumed this press
    uint32_t down_since_ms;
} button_state_t;

// Updates a button's debounced state; returns true on a short-press release.
static bool poll_button_short(button_state_t *b, uint32_t now_ms)
{
    const bool read = board_button_pressed(b->button);
    const bool stable = (read == b->last_read);  // two equal readings in a row
    b->last_read = read;
    if (!stable) {
        return false;
    }

    if (read && !b->down) {
        b->down = true;
        b->long_sent = false;
        b->down_since_ms = now_ms;
    } else if (!read && b->down) {
        b->down = false;
        return !b->long_sent;
    }
    return false;
}

static nvs_handle_t s_nvs;
static bool s_nvs_open;

static void load_saved_progress(int *level, int *max_level)
{
    *level = 0;
    *max_level = 0;
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK || nvs_open("circle", NVS_READWRITE, &s_nvs) != ESP_OK) {
        return;
    }
    s_nvs_open = true;
    int32_t saved = 0, saved_max = 0;
    if (nvs_get_i32(s_nvs, "level", &saved) == ESP_OK && saved >= 0 && saved < level_count) {
        *level = (int)saved;
    }
    if (nvs_get_i32(s_nvs, "max_level", &saved_max) == ESP_OK && saved_max >= *level && saved_max < level_count) {
        *max_level = (int)saved_max;
    } else {
        *max_level = *level;
    }
}

static void save_progress(int level, int max_level)
{
    if (s_nvs_open) {
        nvs_set_i32(s_nvs, "level", level);
        nvs_set_i32(s_nvs, "max_level", max_level);
        nvs_commit(s_nvs);
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK(board_init());
    const bool is_v2 = board_revision() == BOARD_REV_V2;
    ESP_LOGI(TAG, "Board revision: %s", is_v2 ? "V2 (CO5300 + CST820)" : "original (SH8601 + FT3168)");
    if (!board_touch_present()) {
        ESP_LOGW(TAG, "No touch controller found; the game cannot be played");
    }

    ESP_ERROR_CHECK(display_init(is_v2 ? CO5300_COLUMN_OFFSET : 0));
    sound_init();
    puzzle_cache_start();
    game_set_puzzle_source(puzzle_cache_take);
    int initial_level = 0, initial_max_level = 0;
    load_saved_progress(&initial_level, &initial_max_level);
    const int64_t begin = esp_timer_get_time();
    game_init(esp_random());
    game_set_max_level(initial_max_level);
    if (initial_level > 0) {
        game_load_level(initial_level);
    }
    const int64_t drawn = esp_timer_get_time();
    game_set_sound_handler(sound_play);
    display_flush();
    ESP_LOGI(TAG, "First screen: drawn in %lld ms, sent to the panel in %lld ms", (drawn - begin) / 1000,
             (esp_timer_get_time() - drawn) / 1000);
    display_set_brightness(0);
    sound_play(GAME_SOUND_SOLVED);

    button_state_t boot = {.button = BOARD_BUTTON_BOOT}, pwr = {.button = BOARD_BUTTON_PWR};
    bool both_down = false, reset_sent = false;
    uint32_t both_since_ms = 0;
    uint32_t last_active_ms = (uint32_t)(esp_timer_get_time() / 1000);
    uint32_t level_since_ms = last_active_ms;
    int brightness = 0;  // starts at 0 so the first puzzle fades in from black
    int logged_level = game_level();
    int logged_max_level = game_max_level();
    uint32_t logged_puzzle = game_puzzle_id();
    uint32_t logged_solved = game_solved_count();
    bool powered_off = false;
    ESP_LOGI(TAG, "Puzzle %d (unlocked up to %d)", logged_level + 1, logged_max_level + 1);

    while (true) {
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

        const bool boot_short = poll_button_short(&boot, now_ms);
        const bool pwr_short = poll_button_short(&pwr, now_ms);

        // Holding both buttons together for 3 s resets progress back to puzzle 1
        // without triggering single-button power-off or short presses on release.
        if (boot.down && pwr.down) {
            if (!both_down) {
                both_down = true;
                both_since_ms = now_ms;
                boot.long_sent = true;
                pwr.long_sent = true;
            }
            if (!powered_off && !reset_sent && now_ms - both_since_ms >= RESET_HOLD_MS) {
                reset_sent = true;
                ESP_LOGI(TAG, "BOOT + PWR held for %lu s: reset progress to puzzle 1",
                         (unsigned long)(RESET_HOLD_MS / 1000));
                game_set_max_level(0);
                game_load_level(0);
                logged_level = 0;
                logged_max_level = 0;
                save_progress(0, 0);
                sound_play(GAME_SOUND_SOLVED);
                last_active_ms = now_ms;
            }
        } else if (!boot.down && !pwr.down) {
            both_down = false;
            reset_sent = false;
        }

        const uint32_t hold_ms = powered_off ? POWER_ON_MS : POWER_OFF_MS;
        const bool boot_long = !both_down && boot.down && !boot.long_sent && now_ms - boot.down_since_ms >= hold_ms;
        const bool pwr_long = !both_down && pwr.down && !pwr.long_sent && now_ms - pwr.down_since_ms >= hold_ms;
        if (boot_long || pwr_long) {
            if (boot_long) boot.long_sent = true;
            if (pwr_long) pwr.long_sent = true;
            powered_off = !powered_off;
            ESP_LOGI(TAG, "%s held for %lu s: power %s", boot_long ? "BOOT" : "PWR",
                     (unsigned long)(hold_ms / 1000), powered_off ? "off" : "on");
            if (powered_off) {
                sound_play(GAME_SOUND_LIFT);
                audio_set_power(false);
                display_set_power(false);
                brightness = 0;
            } else {
                display_set_power(true);
                audio_set_power(true);
                vTaskDelay(pdMS_TO_TICKS(20));  // let the speaker amp settle before the startup sound
                sound_play(GAME_SOUND_SOLVED);
                last_active_ms = now_ms;
                level_since_ms = (uint32_t)(esp_timer_get_time() / 1000);
                brightness = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (powered_off) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (boot_short) {
            ESP_LOGI(TAG, "BOOT pressed: next puzzle");
            game_next_level();
        } else if (pwr_short) {
            ESP_LOGI(TAG, "PWR pressed: previous puzzle");
            game_previous_level();
        }

        game_touch_t touch = {0};
        touch.pressed = board_touch_read(&touch.x, &touch.y);
        if (touch.pressed || boot.down || pwr.down || boot_short || pwr_short) {
            last_active_ms = now_ms;
        }

        game_update(&touch, now_ms);

        if (game_solved_count() != logged_solved) {
            logged_solved = game_solved_count();
            ESP_LOGI(TAG, "Puzzle %d solved", logged_level + 1);
            if (game_max_level() != logged_max_level) {
                logged_max_level = game_max_level();
                save_progress(logged_level, logged_max_level);
            }
        }

        // When a new puzzle opens, blank the panel before flushing the new
        // framebuffer so it gradually lights up from black in sync with the sound.
        bool new_puzzle = false;
        if (game_puzzle_id() != logged_puzzle) {
            new_puzzle = true;
            logged_puzzle = game_puzzle_id();
            brightness = 0;
            display_set_brightness(0);
        }
        display_flush();
        if (new_puzzle) {
            if (game_level() != logged_level || game_max_level() != logged_max_level) {
                logged_level = game_level();
                logged_max_level = game_max_level();
                save_progress(logged_level, logged_max_level);
            }
            ESP_LOGI(TAG, "Puzzle %d", logged_level + 1);
            level_since_ms = (uint32_t)(esp_timer_get_time() / 1000);
        }

        const uint32_t level_age_ms = (uint32_t)(esp_timer_get_time() / 1000) - level_since_ms;
        int target_brightness =
            (now_ms - last_active_ms >= IDLE_DIM_MS) ? BRIGHTNESS_DIM : BRIGHTNESS_ACTIVE;
        const int fade_out = game_screen_fade();
        if (fade_out < 255) {
            // Smoothly fade the solved screen down to black before the next puzzle opens.
            const int out_b = target_brightness * fade_out / 255;
            if (brightness != out_b) {
                brightness = out_b;
                display_set_brightness((uint8_t)brightness);
            }
        } else if (level_age_ms < FADE_IN_MS) {
            // Quadratic gamma fade-in from 0 to target_brightness over FADE_IN_MS.
            const int fade = (int)((uint64_t)target_brightness * level_age_ms * level_age_ms /
                                   ((uint64_t)FADE_IN_MS * FADE_IN_MS));
            if (brightness != fade) {
                brightness = fade;
                display_set_brightness((uint8_t)brightness);
            }
        } else if (brightness != target_brightness) {
            if (brightness < target_brightness) {
                brightness += 15;
                if (brightness > target_brightness) brightness = target_brightness;
            } else {
                brightness -= 2;
                if (brightness < target_brightness) brightness = target_brightness;
            }
            display_set_brightness((uint8_t)brightness);
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
