#include "ui.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "board.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "sd_client.h"

#define COLOR_BG    0x101418
#define COLOR_CARD  0x1B222C
#define COLOR_TEXT  0xE6EDF3
#define COLOR_MUTED 0x8B949E
#define COLOR_GREEN 0x3FB950
#define COLOR_RED   0xF85149
#define COLOR_AMBER 0xD29922
#define COLOR_BLUE  0x58A6FF
#define COLOR_PRESSED 0x2D3846

static lv_obj_t *s_list_screen;
static lv_obj_t *s_detail_screen;
static lv_obj_t *s_list;
static lv_obj_t *s_status_label;
static lv_obj_t *s_detail_name;
static lv_obj_t *s_detail_meta;
static lv_obj_t *s_detail_prompt;
static lv_obj_t *s_detail_hint;
static lv_obj_t *s_prompt_ta;
static lv_obj_t *s_keyboard;
static lv_obj_t *s_reply_label;
static lv_obj_t *s_rows[SD_MAX_AGENTS];

// Button mode: the selected row (tracked by id across refreshes) and the
// selected quick reply on the detail screen. Reply 0 goes back.
static bool s_has_touch;
static int s_selected;
static char s_selected_id[SD_ID_LEN];
static int s_reply;
static const char *const s_replies[] = {"< Back", "yes", "continue", "1", "2", "3", "no"};
#define REPLY_COUNT ((int)(sizeof(s_replies) / sizeof(s_replies[0])))
#define BUTTON_HOLD_MS 700

static lv_obj_t *s_voice_bar;
static lv_obj_t *s_voice_label;

static sd_snapshot_t s_shown;
static sd_snapshot_t s_pending;
static sd_agent_t s_current;
static SemaphoreHandle_t s_lock;
static volatile bool s_dirty;
static char s_last_state[16] = "";

static void rebuild_list(void);

static uint32_t status_color(const char *status)
{
    if (strstr(status, "WORK") != NULL || strstr(status, "BUSY") != NULL) {
        return COLOR_GREEN;
    }
    if (strstr(status, "EXIT") != NULL || strstr(status, "ERROR") != NULL ||
        strstr(status, "FAIL") != NULL) {
        return COLOR_RED;
    }
    if (strstr(status, "WAIT") != NULL || strstr(status, "PERM") != NULL) {
        return COLOR_AMBER;
    }
    if (strstr(status, "IDLE") != NULL) {
        return COLOR_MUTED;
    }
    return COLOR_BLUE;
}

static uint32_t snapshot_hash(const sd_snapshot_t *snapshot)
{
    uint32_t hash = 2166136261u;
    const unsigned char *bytes = (const unsigned char *)snapshot;
    for (size_t i = 0; i < sizeof(*snapshot); i++) {
        hash = (hash ^ bytes[i]) * 16777619u;
    }
    return hash;
}

static void on_snapshot(const sd_snapshot_t *snapshot)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_pending = *snapshot;
    s_dirty = true;
    xSemaphoreGive(s_lock);
}

static void back_clicked(lv_event_t *event)
{
    (void)event;
    lv_obj_clear_state(s_prompt_ta, LV_STATE_FOCUSED);
    lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    rebuild_list();
    lv_indev_reset(NULL, NULL);
    lv_screen_load(s_list_screen);
}

static void do_send(void)
{
    const char *text = lv_textarea_get_text(s_prompt_ta);
    if (text == NULL || text[0] == '\0') {
        return;
    }
    if (sd_client_send_prompt(s_current.id, text)) {
        lv_label_set_text(s_detail_hint, "queued");
    } else {
        lv_label_set_text(s_detail_hint, "busy, try again");
    }
    lv_textarea_set_text(s_prompt_ta, "");
}

static void send_clicked(lv_event_t *event)
{
    (void)event;
    do_send();
}

static void keyboard_ready(lv_event_t *event)
{
    (void)event;
    do_send();
    lv_obj_clear_state(s_prompt_ta, LV_STATE_FOCUSED);
    lv_indev_reset(NULL, NULL);
    lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
}

static void prompt_focus(lv_event_t *event)
{
    (void)event;
    lv_obj_clear_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_keyboard_set_textarea(s_keyboard, s_prompt_ta);
}

static void update_reply(void)
{
    if (s_reply_label != NULL) {
        lv_label_set_text_fmt(s_reply_label, "%s", s_replies[s_reply]);
    }
}

static void open_detail(const sd_agent_t *agent)
{
    s_current = *agent;
    lv_label_set_text(s_detail_name, agent->name);
    lv_label_set_text_fmt(s_detail_meta, "%s  ·  %s\n%s", agent->status,
                          agent->model[0] != '\0' ? agent->model : agent->agent_type,
                          agent->directory);
    lv_label_set_text(s_detail_prompt,
                      agent->last_prompt[0] != '\0' ? agent->last_prompt : "(no prompt yet)");
    lv_label_set_text(s_detail_hint, "");
    lv_textarea_set_text(s_prompt_ta, "");
    lv_obj_clear_state(s_prompt_ta, LV_STATE_FOCUSED);
    lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    s_reply = 0;
    update_reply();
    lv_screen_load(s_detail_screen);
}

static void row_clicked(lv_event_t *event)
{
    int index = (int)(intptr_t)lv_event_get_user_data(event);
    if (index >= 0 && index < s_shown.count) {
        open_detail(&s_shown.agents[index]);
    }
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                            uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static void add_row(int index, const sd_agent_t *agent)
{
    lv_obj_t *row = lv_obj_create(s_list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, lv_pct(100), 58);
    lv_obj_set_style_bg_color(row, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(COLOR_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_radius(row, 8, 0);
    lv_obj_set_style_pad_all(row, 6, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, row_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)index);
    lv_obj_set_style_border_color(row, lv_color_hex(COLOR_BLUE), 0);
    lv_obj_set_style_border_width(row, 0, 0);
    s_rows[index] = row;

    lv_obj_t *bar = lv_obj_create(row);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 4, lv_pct(100));
    lv_obj_set_style_radius(bar, 2, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(status_color(agent->status)), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);

    lv_obj_t *column = lv_obj_create(row);
    lv_obj_remove_style_all(column);
    lv_obj_set_flex_grow(column, 1);
    lv_obj_set_height(column, lv_pct(100));
    lv_obj_set_flex_flow(column, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(column, 0, 0);
    lv_obj_set_style_pad_row(column, 1, 0);
    lv_obj_clear_flag(column, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *name = make_label(column, agent->name, &lv_font_montserrat_14, COLOR_TEXT);
    lv_obj_set_width(name, lv_pct(100));
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);

    char meta[SD_STATUS_LEN + SD_MODEL_LEN + SD_TYPE_LEN + 8];
    snprintf(meta, sizeof(meta), "%s · %s", agent->status,
             agent->model[0] != '\0' ? agent->model : agent->agent_type);
    lv_obj_t *meta_label = make_label(column, meta, &lv_font_montserrat_12,
                                      status_color(agent->status));
    lv_obj_set_width(meta_label, lv_pct(100));
    lv_label_set_long_mode(meta_label, LV_LABEL_LONG_DOT);

    const char *detail = agent->last_prompt[0] != '\0' ? agent->last_prompt : agent->directory;
    lv_obj_t *detail_label = make_label(column, detail, &lv_font_montserrat_10, COLOR_MUTED);
    lv_obj_set_width(detail_label, lv_pct(100));
    lv_label_set_long_mode(detail_label, LV_LABEL_LONG_DOT);
}

static void select_row(int index, lv_anim_enable_t anim)
{
    if (index < 0 || index >= s_shown.count || s_rows[index] == NULL) {
        return;
    }
    for (int i = 0; i < s_shown.count; i++) {
        if (s_rows[i] != NULL) {
            lv_obj_set_style_border_width(s_rows[i], i == index ? 2 : 0, 0);
        }
    }
    s_selected = index;
    strlcpy(s_selected_id, s_shown.agents[index].id, sizeof(s_selected_id));
    lv_obj_scroll_to_view(s_rows[index], anim);
}

static void rebuild_list(void)
{
    // Keep the scroll position across refreshes so a status change does not
    // throw the list back to the top.
    int32_t scroll_y = lv_obj_get_scroll_y(s_list);
    lv_obj_clean(s_list);
    memset(s_rows, 0, sizeof(s_rows));
    if (s_shown.count == 0) {
        lv_obj_t *empty = make_label(s_list, "No agents running", &lv_font_montserrat_14,
                                     COLOR_MUTED);
        lv_obj_center(empty);
        return;
    }
    for (int i = 0; i < s_shown.count; i++) {
        add_row(i, &s_shown.agents[i]);
    }
    lv_obj_update_layout(s_list);
    if (s_has_touch) {
        lv_obj_scroll_to_y(s_list, scroll_y, LV_ANIM_OFF);
        return;
    }
    s_selected = 0;
    for (int i = 0; i < s_shown.count; i++) {
        if (strcmp(s_shown.agents[i].id, s_selected_id) == 0) {
            s_selected = i;
            break;
        }
    }
    select_row(s_selected, LV_ANIM_OFF);
}

static void build_list_screen(void)
{
    s_list_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_list_screen, lv_color_hex(COLOR_BG), 0);
    lv_obj_clear_flag(s_list_screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = make_label(s_list_screen, "SUPER DESKTOP", &lv_font_montserrat_14,
                                 COLOR_TEXT);
    lv_obj_set_pos(title, 8, 5);

    s_status_label = make_label(s_list_screen, "starting", &lv_font_montserrat_10, COLOR_MUTED);
    lv_obj_align(s_status_label, LV_ALIGN_TOP_RIGHT, -8, 8);

    s_list = lv_obj_create(s_list_screen);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_pos(s_list, 4, 26);
    lv_obj_set_size(s_list, 232, 210);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 4, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);
}

static void build_detail_screen(void)
{
    s_detail_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_detail_screen, lv_color_hex(COLOR_BG), 0);
    lv_obj_clear_flag(s_detail_screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back = lv_obj_create(s_detail_screen);
    lv_obj_remove_style_all(back);
    lv_obj_set_pos(back, 4, 2);
    lv_obj_set_size(back, 54, 22);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, back_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_label = make_label(back, "< Back", &lv_font_montserrat_12, COLOR_BLUE);
    lv_obj_center(back_label);


    s_detail_name = make_label(s_detail_screen, "", &lv_font_montserrat_12, COLOR_TEXT);
    lv_obj_set_pos(s_detail_name, 64, 6);
    lv_obj_set_width(s_detail_name, 172);
    lv_label_set_long_mode(s_detail_name, LV_LABEL_LONG_DOT);

    s_detail_meta = make_label(s_detail_screen, "", &lv_font_montserrat_10, COLOR_MUTED);
    lv_obj_set_pos(s_detail_meta, 6, 28);
    lv_obj_set_width(s_detail_meta, 228);
    lv_obj_set_height(s_detail_meta, 34);
    lv_label_set_long_mode(s_detail_meta, LV_LABEL_LONG_WRAP);

    s_detail_prompt = make_label(s_detail_screen, "", &lv_font_montserrat_10, COLOR_TEXT);
    lv_obj_set_pos(s_detail_prompt, 6, 62);
    lv_obj_set_width(s_detail_prompt, 228);
    lv_obj_set_height(s_detail_prompt, 34);
    lv_label_set_long_mode(s_detail_prompt, LV_LABEL_LONG_WRAP);

    s_prompt_ta = lv_textarea_create(s_detail_screen);
    lv_obj_set_pos(s_prompt_ta, 6, 98);
    lv_obj_set_size(s_prompt_ta, 176, 32);
    lv_textarea_set_one_line(s_prompt_ta, true);
    lv_textarea_set_placeholder_text(s_prompt_ta, "prompt...");
    lv_obj_set_style_text_font(s_prompt_ta, &lv_font_montserrat_12, 0);
    lv_obj_add_event_cb(s_prompt_ta, prompt_focus, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *send = lv_obj_create(s_detail_screen);
    lv_obj_remove_style_all(send);
    lv_obj_set_pos(send, 188, 98);
    lv_obj_set_size(send, 46, 32);
    lv_obj_set_style_bg_color(send, lv_color_hex(COLOR_BLUE), 0);
    lv_obj_set_style_bg_opa(send, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(send, 6, 0);
    lv_obj_add_flag(send, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(send, send_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *send_label = make_label(send, "Send", &lv_font_montserrat_12, COLOR_BG);
    lv_obj_center(send_label);

    s_detail_hint = make_label(s_detail_screen, "", &lv_font_montserrat_10, COLOR_GREEN);
    lv_obj_set_pos(s_detail_hint, 6, 132);

    if (!s_has_touch) {
        lv_obj_add_flag(s_prompt_ta, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(send, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(back, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_detail_name, 6, 6);
        lv_obj_set_width(s_detail_name, 228);

        lv_obj_t *chip = lv_obj_create(s_detail_screen);
        lv_obj_remove_style_all(chip);
        lv_obj_set_pos(chip, 6, 104);
        lv_obj_set_size(chip, 228, 40);
        lv_obj_set_style_bg_color(chip, lv_color_hex(COLOR_CARD), 0);
        lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(chip, 8, 0);
        lv_obj_set_style_border_color(chip, lv_color_hex(COLOR_BLUE), 0);
        lv_obj_set_style_border_width(chip, 2, 0);
        s_reply_label = make_label(chip, "", &lv_font_montserrat_20, COLOR_TEXT);
        lv_obj_center(s_reply_label);

        lv_obj_t *help = make_label(s_detail_screen, "press: next   hold: send",
                                    &lv_font_montserrat_10, COLOR_MUTED);
        lv_obj_set_pos(help, 6, 150);
        lv_obj_set_pos(s_detail_hint, 6, 166);
    }

    s_keyboard = lv_keyboard_create(s_detail_screen);
    lv_obj_set_size(s_keyboard, 232, 102);
    lv_obj_align(s_keyboard, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_obj_add_event_cb(s_keyboard, keyboard_ready, LV_EVENT_READY, NULL);
    lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
}

static void voice_bar(const char *text, uint32_t color)
{
    if (text == NULL) {
        lv_obj_add_flag(s_voice_bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_set_style_bg_color(s_voice_bar, lv_color_hex(color), 0);
    lv_label_set_text(s_voice_label, text);
    lv_obj_clear_flag(s_voice_bar, LV_OBJ_FLAG_HIDDEN);
}

static void next_row(void)
{
    if (s_shown.count > 0) {
        select_row((s_selected + 1) % s_shown.count, LV_ANIM_ON);
    }
}

static void send_reply(void)
{
    if (s_reply == 0) {
        rebuild_list();
        lv_screen_load(s_list_screen);
    } else if (sd_client_send_prompt(s_current.id, s_replies[s_reply])) {
        lv_label_set_text_fmt(s_detail_hint, "sent \"%s\"", s_replies[s_reply]);
        s_reply = 0;
        update_reply();
    } else {
        lv_label_set_text(s_detail_hint, "busy, try again");
    }
}

static void voice_send(void)
{
    size_t len = 0;
    uint8_t *wav = audio_record_stop(&len);
    if (wav == NULL) {
        voice_bar("too short", COLOR_MUTED);
        return;
    }
    if (s_selected < 0 || s_selected >= s_shown.count) {
        free(wav);
        voice_bar("no session", COLOR_RED);
        return;
    }
    if (!sd_client_send_voice(s_shown.agents[s_selected].id, wav, len)) {
        voice_bar("busy, try again", COLOR_RED);
    }
}

// List: press = next session, hold = talk to the selected session (recording
// starts on press so no words are lost).
// Quick replies: press = next reply, hold = send it.
static void button_poll(void)
{
    static bool down;
    static bool held;
    static bool recording;
    static int64_t since;
    bool now_down = gpio_get_level(BOARD_PIN_BOOT_BUTTON) == 0;
    int64_t now = esp_timer_get_time() / 1000;
    bool on_list = lv_screen_active() == s_list_screen;

    if (now_down && !down) {
        since = now;
        held = false;
        recording = on_list && audio_ready() && s_shown.count > 0 && !audio_playing();
        if (recording) {
            audio_record_start();
        }
    } else if (now_down && !held && now - since >= BUTTON_HOLD_MS) {
        held = true;
        if (!on_list) {
            send_reply();
        } else if (!recording) {
            voice_bar(audio_playing() ? "speaking..." : "no microphone", COLOR_MUTED);
        }
    } else if (now_down && held && recording) {
        static int shown = -1;
        int seconds = audio_record_seconds();
        if (seconds != shown) {
            shown = seconds;
            char text[48];
            snprintf(text, sizeof(text), "listening  %ds", seconds);
            voice_bar(text, COLOR_RED);
        }
    } else if (!now_down && down) {
        if (held && recording) {
            voice_send();
        } else if (recording) {
            audio_record_cancel();
        }
        recording = false;
        if (!held && now - since >= 30) {
            if (on_list) {
                next_row();
            } else {
                s_reply = (s_reply + 1) % REPLY_COUNT;
                update_reply();
            }
        }
    }
    down = now_down;
}

static void voice_status_poll(void)
{
    static const char *last = "";
    static bool was_playing;
    static int64_t hide_at;
    int64_t now = esp_timer_get_time() / 1000;
    const char *state = sd_client_voice_state();
    bool playing = audio_playing();

    if (state != last) {
        last = state;
        if (strcmp(state, "sending") == 0) {
            voice_bar("sending...", COLOR_AMBER);
            hide_at = 0;
        } else if (strcmp(state, "sent") == 0) {
            voice_bar("sent, waiting for the answer", COLOR_GREEN);
            hide_at = now + 4000;
        } else if (strcmp(state, "failed") == 0) {
            voice_bar("send failed", COLOR_RED);
            hide_at = now + 4000;
        }
    }
    if (playing != was_playing) {
        was_playing = playing;
        if (playing) {
            voice_bar("speaking...", COLOR_BLUE);
            hide_at = 0;
        } else {
            hide_at = now + 500;
        }
    }
    if (hide_at != 0 && now >= hide_at) {
        hide_at = 0;
        voice_bar(NULL, 0);
    }
}

static bool finger_down(void)
{
    lv_indev_t *indev = lv_indev_get_next(NULL);
    return indev != NULL && lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED;
}

static void ui_task(void *arg)
{
    (void)arg;
    uint32_t last_hash = 0;

    while (true) {
        if (s_dirty) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_dirty) {
                s_shown = s_pending;
                s_dirty = false;
            }
            xSemaphoreGive(s_lock);

            uint32_t hash = snapshot_hash(&s_shown);
            if (hash != last_hash && !finger_down()) {
                last_hash = hash;
                if (lv_screen_active() == s_list_screen) {
                    rebuild_list();
                }
            }
        }

        const char *state = sd_client_state();
        if (strcmp(state, s_last_state) != 0) {
            strlcpy(s_last_state, state, sizeof(s_last_state));
            lv_label_set_text(s_status_label, state);
        }

        if (!s_has_touch) {
            button_poll();
        }
        voice_status_poll();
        lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void ui_start(bool has_touch)
{
    s_has_touch = has_touch;
    if (!has_touch) {
        gpio_config_t button = {
            .pin_bit_mask = 1ULL << BOARD_PIN_BOOT_BUTTON,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
        };
        gpio_config(&button);
    }
    s_lock = xSemaphoreCreateMutex();
    build_list_screen();
    build_detail_screen();

    s_voice_bar = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_voice_bar);
    lv_obj_set_size(s_voice_bar, 240, 30);
    lv_obj_align(s_voice_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_voice_bar, LV_OPA_COVER, 0);
    s_voice_label = make_label(s_voice_bar, "", &lv_font_montserrat_14, COLOR_TEXT);
    lv_obj_center(s_voice_label);
    lv_obj_add_flag(s_voice_bar, LV_OBJ_FLAG_HIDDEN);
    lv_screen_load(s_list_screen);

    sd_client_start(on_snapshot);
    xTaskCreate(ui_task, "ui", 10240, NULL, 5, NULL);
}
