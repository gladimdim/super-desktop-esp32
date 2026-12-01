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
#include "sd_fonts.h"
#include "sd_store.h"
#include "sd_wifi_portal.h"
#include "sdkconfig.h"
#include "speak_server.h"

#define COLOR_BG      0x101418
#define COLOR_CARD    0x1B222C
#define COLOR_TEXT    0xE6EDF3
#define COLOR_MUTED   0x8B949E
#define COLOR_GREEN   0x3FB950
#define COLOR_RED     0xF85149
#define COLOR_AMBER   0xD29922
#define COLOR_BLUE    0x58A6FF
#define COLOR_PRESSED 0x2D3846

#define MAX_LIST_ROWS  (SD_MAX_AGENTS + 1)
#define MAX_SETUP_ROWS (SD_MAX_PCS + SD_MAX_DISCOVERED + 5)

#define BUTTON_DEBOUNCE_MS 30
#define BUTTON_DOUBLE_MS   320
#define BUTTON_HOLD_MS     700

typedef enum {
    BTN_EVT_NONE = 0,
    BTN_EVT_PRESS_DOWN,
    BTN_EVT_SHORT_RELEASE,
    BTN_EVT_CLICK,
    BTN_EVT_DOUBLE_CLICK,
    BTN_EVT_HOLD_START,
    BTN_EVT_HOLD_RELEASE,
} button_event_t;

typedef struct {
    bool down;
    bool held;
    int pending_clicks;
    int64_t press_ms;
    int64_t release_ms;
} button_t;

typedef enum {
    SETUP_SAVED_PC = 0,
    SETUP_DISCOVERED_PC,
    SETUP_RESCAN,
    SETUP_NOTIFY_SOUND,
    SETUP_WIFI,
    SETUP_FORGET,
    SETUP_BACK,
} setup_action_t;

typedef struct {
    setup_action_t action;
    int index;
    char title[48];
    char subtitle[96];
    uint32_t accent;
} setup_item_t;

static lv_obj_t *s_list_screen;
static lv_obj_t *s_detail_screen;
static lv_obj_t *s_setup_screen;
static lv_obj_t *s_pair_screen;
static lv_obj_t *s_wifi_screen;

static lv_obj_t *s_list;
static lv_obj_t *s_list_title;
static lv_obj_t *s_status_label;
static lv_obj_t *s_rows[MAX_LIST_ROWS];
static int s_list_row_count;

static lv_obj_t *s_detail_name;
static lv_obj_t *s_detail_meta;
static lv_obj_t *s_detail_prompt;
static lv_obj_t *s_detail_hint;
static lv_obj_t *s_prompt_ta;
static lv_obj_t *s_keyboard;
static lv_obj_t *s_reply_label;

static lv_obj_t *s_setup_list;
static lv_obj_t *s_setup_status;
static lv_obj_t *s_setup_rows[MAX_SETUP_ROWS];
static setup_item_t s_setup_items[MAX_SETUP_ROWS];
static int s_setup_count;
static int s_setup_sel;

static lv_obj_t *s_pair_pc_label;
static lv_obj_t *s_pair_code_label;
static lv_obj_t *s_pair_instr_label;
static lv_obj_t *s_pair_status_label;
static lv_obj_t *s_pair_cancel_btn;

static lv_obj_t *s_wifi_qr;
static lv_obj_t *s_wifi_ssid_label;
static lv_obj_t *s_wifi_url_label;
static lv_obj_t *s_wifi_status_label;
static lv_obj_t *s_wifi_hint_label;
static lv_obj_t *s_wifi_cancel_btn;
static bool s_wifi_saw_portal;

static bool s_has_touch;
static bool s_ignore_until_release;
static int s_selected;
static char s_selected_id[SD_ID_LEN];
static int s_reply;
static const char *const s_replies[] = {"yes", "continue", "1", "2", "3", "no", "< Back"};
#define REPLY_COUNT ((int)(sizeof(s_replies) / sizeof(s_replies[0])))

static lv_obj_t *s_voice_bar;
static lv_obj_t *s_voice_label;

static sd_snapshot_t s_shown;
static sd_snapshot_t s_pending;
static sd_agent_t s_current;
static SemaphoreHandle_t s_lock;
static volatile bool s_dirty;
static char s_last_state[20] = "";

static void rebuild_list(void);
static void rebuild_setup_list(void);
static void open_setup(void);
static void open_wifi_setup(void);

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

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                            uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static void refresh_list_header(void)
{
    if (s_list_title == NULL) {
        return;
    }
    sd_pc_profile_t pc;
    if (sd_store_get_active_pc(&pc) && pc.name[0] != '\0') {
        lv_label_set_text(s_list_title, pc.name);
    } else {
        lv_label_set_text(s_list_title, "SUPER DESKTOP");
    }
}

static void return_to_list(void)
{
    lv_obj_clear_state(s_prompt_ta, LV_STATE_FOCUSED);
    lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
    refresh_list_header();
    rebuild_list();
    lv_indev_reset(NULL, NULL);
    lv_screen_load(s_list_screen);
}

static void back_clicked(lv_event_t *event)
{
    (void)event;
    return_to_list();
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
    } else if (index == s_shown.count) {
        open_setup();
    }
}

static lv_obj_t *make_card_row(lv_obj_t *parent, uint32_t accent,
                               const char *title, const char *subtitle,
                               const char *detail, lv_event_cb_t cb, int index)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, lv_pct(100), detail != NULL ? 62 : 46);
    lv_obj_set_style_bg_color(row, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(COLOR_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_radius(row, 8, 0);
    lv_obj_set_style_pad_ver(row, 5, 0);
    lv_obj_set_style_pad_hor(row, 6, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);
    lv_obj_set_style_border_color(row, lv_color_hex(COLOR_BLUE), 0);
    lv_obj_set_style_border_width(row, 0, 0);

    lv_obj_t *bar = lv_obj_create(row);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 4, lv_pct(100));
    lv_obj_set_style_radius(bar, 2, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(accent), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);

    lv_obj_t *column = lv_obj_create(row);
    lv_obj_remove_style_all(column);
    lv_obj_set_flex_grow(column, 1);
    lv_obj_set_height(column, lv_pct(100));
    lv_obj_set_flex_flow(column, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(column, 0, 0);
    lv_obj_set_style_pad_row(column, 1, 0);
    lv_obj_clear_flag(column, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *name_lbl = make_label(column, title, &sd_font_14, COLOR_TEXT);
    lv_obj_set_width(name_lbl, lv_pct(100));
    lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);

    if (subtitle != NULL) {
        lv_obj_t *sub_lbl = make_label(column, subtitle, &sd_font_12, accent);
        lv_obj_set_width(sub_lbl, lv_pct(100));
        lv_label_set_long_mode(sub_lbl, LV_LABEL_LONG_DOT);
    }

    if (detail != NULL) {
        lv_obj_t *det_lbl = make_label(column, detail, &sd_font_10, COLOR_MUTED);
        lv_obj_set_width(det_lbl, lv_pct(100));
        lv_label_set_long_mode(det_lbl, LV_LABEL_LONG_DOT);
    }
    return row;
}

static void add_row(int index, const sd_agent_t *agent)
{
    char meta[SD_STATUS_LEN + SD_MODEL_LEN + SD_TYPE_LEN + 8];
    snprintf(meta, sizeof(meta), "%s · %s", agent->status,
             agent->model[0] != '\0' ? agent->model : agent->agent_type);
    const char *detail = agent->last_prompt[0] != '\0' ? agent->last_prompt : agent->directory;
    s_rows[index] = make_card_row(s_list, status_color(agent->status), agent->name,
                                  meta, detail, row_clicked, index);
}

static void select_row(int index, lv_anim_enable_t anim)
{
    if (index < 0 || index >= s_list_row_count || s_rows[index] == NULL) {
        return;
    }
    for (int i = 0; i < s_list_row_count; i++) {
        if (s_rows[i] != NULL) {
            lv_obj_set_style_border_width(s_rows[i], i == index ? 2 : 0, 0);
        }
    }
    s_selected = index;
    if (index < s_shown.count) {
        strlcpy(s_selected_id, s_shown.agents[index].id, sizeof(s_selected_id));
    } else {
        strlcpy(s_selected_id, "__setup__", sizeof(s_selected_id));
    }
    lv_obj_scroll_to_view(s_rows[index], anim);
}

static void rebuild_list(void)
{
    int32_t scroll_y = lv_obj_get_scroll_y(s_list);
    lv_obj_clean(s_list);
    memset(s_rows, 0, sizeof(s_rows));
    s_list_row_count = 0;

    if (s_shown.count == 0) {
        const char *msg = sd_client_paired() ? "No agents running" : "Not paired to a PC";
        lv_obj_t *empty = make_label(s_list, msg, &sd_font_12, COLOR_MUTED);
        lv_obj_set_width(empty, lv_pct(100));
    }
    for (int i = 0; i < s_shown.count; i++) {
        add_row(i, &s_shown.agents[i]);
    }
    s_rows[s_shown.count] = make_card_row(s_list, COLOR_BLUE, "Switch PC / Setup",
                                          "LAN discovery · Wi-Fi", NULL,
                                          row_clicked, s_shown.count);
    s_list_row_count = s_shown.count + 1;

    lv_obj_update_layout(s_list);
    if (s_has_touch) {
        lv_obj_scroll_to_y(s_list, scroll_y, LV_ANIM_OFF);
        return;
    }
    s_selected = 0;
    if (strcmp(s_selected_id, "__setup__") == 0) {
        s_selected = s_shown.count;
    } else {
        for (int i = 0; i < s_shown.count; i++) {
            if (strcmp(s_shown.agents[i].id, s_selected_id) == 0) {
                s_selected = i;
                break;
            }
        }
    }
    select_row(s_selected, LV_ANIM_OFF);
}

static void build_list_screen(void)
{
    s_list_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_list_screen, lv_color_hex(COLOR_BG), 0);
    lv_obj_clear_flag(s_list_screen, LV_OBJ_FLAG_SCROLLABLE);

    s_list_title = make_label(s_list_screen, "SUPER DESKTOP", &sd_font_14, COLOR_TEXT);
    lv_obj_set_pos(s_list_title, 8, 5);
    lv_obj_set_width(s_list_title, 152);
    lv_label_set_long_mode(s_list_title, LV_LABEL_LONG_DOT);

    s_status_label = make_label(s_list_screen, "starting", &sd_font_10, COLOR_MUTED);
    lv_obj_align(s_status_label, LV_ALIGN_TOP_RIGHT, -8, 8);

    s_list = lv_obj_create(s_list_screen);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_pos(s_list, 4, 26);
    lv_obj_set_size(s_list, 232, s_has_touch ? 210 : 196);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 4, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);

    if (!s_has_touch) {
        lv_obj_t *hint = make_label(s_list_screen, "1x: next  2x: replies  hold: talk",
                                    &sd_font_10, COLOR_MUTED);
        lv_obj_set_pos(hint, 6, 225);
    }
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
    lv_obj_t *back_label = make_label(back, "< Back", &sd_font_12, COLOR_BLUE);
    lv_obj_center(back_label);

    s_detail_name = make_label(s_detail_screen, "", &sd_font_12, COLOR_TEXT);
    lv_obj_set_pos(s_detail_name, 64, 6);
    lv_obj_set_width(s_detail_name, 172);
    lv_label_set_long_mode(s_detail_name, LV_LABEL_LONG_DOT);

    s_detail_meta = make_label(s_detail_screen, "", &sd_font_10, COLOR_MUTED);
    lv_obj_set_pos(s_detail_meta, 6, 24);
    lv_obj_set_width(s_detail_meta, 228);
    lv_obj_set_height(s_detail_meta, 30);
    lv_label_set_long_mode(s_detail_meta, LV_LABEL_LONG_WRAP);

    s_detail_prompt = make_label(s_detail_screen, "", &sd_font_12, COLOR_TEXT);
    lv_obj_set_pos(s_detail_prompt, 6, 56);
    lv_obj_set_width(s_detail_prompt, 228);
    lv_obj_set_height(s_detail_prompt, 40);
    lv_label_set_long_mode(s_detail_prompt, LV_LABEL_LONG_WRAP);

    s_prompt_ta = lv_textarea_create(s_detail_screen);
    lv_obj_set_pos(s_prompt_ta, 6, 98);
    lv_obj_set_size(s_prompt_ta, 176, 32);
    lv_textarea_set_one_line(s_prompt_ta, true);
    lv_textarea_set_placeholder_text(s_prompt_ta, "prompt...");
    lv_obj_set_style_text_font(s_prompt_ta, &sd_font_12, 0);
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
    lv_obj_t *send_label = make_label(send, "Send", &sd_font_12, COLOR_BG);
    lv_obj_center(send_label);

    s_detail_hint = make_label(s_detail_screen, "", &sd_font_10, COLOR_GREEN);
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
        s_reply_label = make_label(chip, "", &sd_font_20, COLOR_TEXT);
        lv_obj_center(s_reply_label);

        lv_obj_t *help = make_label(s_detail_screen, "1x: next  2x: back  hold: send",
                                    &sd_font_10, COLOR_MUTED);
        lv_obj_set_pos(help, 6, 150);
        lv_obj_set_pos(s_detail_hint, 6, 166);
    }

    s_keyboard = lv_keyboard_create(s_detail_screen);
    lv_obj_set_size(s_keyboard, 232, 102);
    lv_obj_align(s_keyboard, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_obj_add_event_cb(s_keyboard, keyboard_ready, LV_EVENT_READY, NULL);
    lv_obj_add_flag(s_keyboard, LV_OBJ_FLAG_HIDDEN);
}

static void open_pair_screen(const char *name, const char *host, uint16_t port)
{
    lv_label_set_text_fmt(s_pair_pc_label, "%s · %s", name, host);
    lv_label_set_text(s_pair_code_label, "...");
    lv_label_set_text(s_pair_status_label, "Generating code...");
    lv_obj_set_style_text_color(s_pair_status_label, lv_color_hex(COLOR_AMBER), 0);
    lv_screen_load(s_pair_screen);
    sd_client_start_code_pair(name, host, port);
}

static void open_wifi_setup(void)
{
    char ap_ssid[32];
    sd_wifi_portal_ssid(ap_ssid);

    char qr_buf[96];
    snprintf(qr_buf, sizeof(qr_buf), "WIFI:T:nopass;S:%s;;", ap_ssid);
    lv_qrcode_update(s_wifi_qr, qr_buf, (uint32_t)strlen(qr_buf));

    lv_label_set_text_fmt(s_wifi_ssid_label, "Wi-Fi: %s", ap_ssid);
    lv_label_set_text(s_wifi_url_label, "Open: http://192.168.4.1");
    lv_label_set_text(s_wifi_status_label, "portal");

    bool can_cancel = sd_store_has_wifi();
    if (s_wifi_hint_label != NULL) {
        lv_label_set_text(s_wifi_hint_label,
                          can_cancel ? "2x / hold: cancel" : "Scan QR with your phone");
    }
    if (s_wifi_cancel_btn != NULL) {
        if (can_cancel) {
            lv_obj_clear_flag(s_wifi_cancel_btn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_wifi_cancel_btn, LV_OBJ_FLAG_HIDDEN);
        }
    }

    s_wifi_saw_portal = false;
    sd_client_enter_wifi_setup();
    lv_screen_load(s_wifi_screen);
}

static void activate_setup_item(int idx)
{
    if (idx < 0 || idx >= s_setup_count) {
        return;
    }
    const setup_item_t *item = &s_setup_items[idx];
    switch (item->action) {
    case SETUP_SAVED_PC: {
        sd_pc_profile_t pc;
        if (sd_store_get_pc(item->index, &pc)) {
            if (pc.token[0] != '\0') {
                sd_client_select_pc(item->index);
                return_to_list();
            } else {
                open_pair_screen(pc.name, pc.host, pc.port);
            }
        }
        break;
    }
    case SETUP_DISCOVERED_PC: {
        sd_discovered_list_t list;
        sd_client_get_discovered(&list);
        if (item->index >= 0 && item->index < list.count) {
            const sd_discovered_pc_t *d = &list.pcs[item->index];
            open_pair_screen(d->name, d->host, d->port);
        }
        break;
    }
    case SETUP_RESCAN:
        sd_client_request_scan();
        rebuild_setup_list();
        break;
    case SETUP_NOTIFY_SOUND: {
        bool next = !sd_store_notify_sound();
        sd_store_set_notify_sound(next);
        if (next) {
            speak_server_play_chime();
        }
        rebuild_setup_list();
        break;
    }
    case SETUP_WIFI:
        open_wifi_setup();
        break;
    case SETUP_FORGET:
        sd_client_forget_active_pc();
        rebuild_setup_list();
        break;
    case SETUP_BACK:
        return_to_list();
        break;
    }
}

static void setup_row_clicked(lv_event_t *event)
{
    int index = (int)(intptr_t)lv_event_get_user_data(event);
    activate_setup_item(index);
}

static void select_setup_row(int index, lv_anim_enable_t anim)
{
    if (index < 0 || index >= s_setup_count || s_setup_rows[index] == NULL) {
        return;
    }
    for (int i = 0; i < s_setup_count; i++) {
        if (s_setup_rows[i] != NULL) {
            lv_obj_set_style_border_width(s_setup_rows[i], i == index ? 2 : 0, 0);
        }
    }
    s_setup_sel = index;
    lv_obj_scroll_to_view(s_setup_rows[index], anim);
}

static void rebuild_setup_list(void)
{
    if (s_setup_list == NULL) {
        return;
    }
    lv_obj_clean(s_setup_list);
    memset(s_setup_rows, 0, sizeof(s_setup_rows));
    s_setup_count = 0;

    int saved_count = sd_store_pc_count();
    int active_idx = sd_store_active_pc_index();
    for (int i = 0; i < saved_count && s_setup_count < MAX_SETUP_ROWS; i++) {
        sd_pc_profile_t pc;
        if (!sd_store_get_pc(i, &pc)) {
            continue;
        }
        setup_item_t *it = &s_setup_items[s_setup_count++];
        it->action = SETUP_SAVED_PC;
        it->index = i;
        snprintf(it->title, sizeof(it->title), "%s%s", i == active_idx ? "* " : "", pc.name);
        const char *tag = pc.token[0] == '\0' ? "needs pair"
                          : (i == active_idx ? "active" : "saved");
        snprintf(it->subtitle, sizeof(it->subtitle), "%s:%u · %s", pc.host,
                 (unsigned)pc.port, tag);
        it->accent = pc.token[0] == '\0' ? COLOR_AMBER
                     : (i == active_idx ? COLOR_GREEN : COLOR_BLUE);
    }

    sd_discovered_list_t disc;
    sd_client_get_discovered(&disc);
    for (int i = 0; i < disc.count && s_setup_count < MAX_SETUP_ROWS; i++) {
        bool already_saved = false;
        for (int s = 0; s < saved_count; s++) {
            sd_pc_profile_t pc;
            if (sd_store_get_pc(s, &pc) &&
                strcmp(pc.host, disc.pcs[i].host) == 0 &&
                pc.port == disc.pcs[i].port) {
                already_saved = true;
                break;
            }
        }
        if (already_saved) {
            continue;
        }
        setup_item_t *it = &s_setup_items[s_setup_count++];
        it->action = SETUP_DISCOVERED_PC;
        it->index = i;
        strlcpy(it->title, disc.pcs[i].name, sizeof(it->title));
        snprintf(it->subtitle, sizeof(it->subtitle), "%s:%u · %s",
                 disc.pcs[i].host, (unsigned)disc.pcs[i].port,
                 disc.pcs[i].manual ? "manual · pair" : "LAN · pair");
        it->accent = COLOR_BLUE;
    }

    if (s_setup_count < MAX_SETUP_ROWS) {
        setup_item_t *it = &s_setup_items[s_setup_count++];
        it->action = SETUP_RESCAN;
        it->index = 0;
        strlcpy(it->title, "Rescan LAN", sizeof(it->title));
        strlcpy(it->subtitle, "Find SUPER DESKTOP PCs", sizeof(it->subtitle));
        it->accent = COLOR_MUTED;
    }
    if (s_setup_count < MAX_SETUP_ROWS) {
        bool snd = sd_store_notify_sound();
        setup_item_t *it = &s_setup_items[s_setup_count++];
        it->action = SETUP_NOTIFY_SOUND;
        it->index = 0;
        strlcpy(it->title, "Finished Sound", sizeof(it->title));
        strlcpy(it->subtitle, snd ? "ON · chime on FINISHED" : "OFF · muted",
                sizeof(it->subtitle));
        it->accent = snd ? COLOR_GREEN : COLOR_MUTED;
    }
    if (s_setup_count < MAX_SETUP_ROWS) {
        setup_item_t *it = &s_setup_items[s_setup_count++];
        it->action = SETUP_WIFI;
        it->index = 0;
        strlcpy(it->title, "Wi-Fi Setup", sizeof(it->title));
        strlcpy(it->subtitle, "Open AP portal & QR", sizeof(it->subtitle));
        it->accent = COLOR_AMBER;
    }
    if (saved_count > 0 && s_setup_count < MAX_SETUP_ROWS) {
        setup_item_t *it = &s_setup_items[s_setup_count++];
        it->action = SETUP_FORGET;
        it->index = 0;
        strlcpy(it->title, "Forget Active PC", sizeof(it->title));
        strlcpy(it->subtitle, "Remove saved token", sizeof(it->subtitle));
        it->accent = COLOR_RED;
    }
    if (sd_client_paired() && s_setup_count < MAX_SETUP_ROWS) {
        setup_item_t *it = &s_setup_items[s_setup_count++];
        it->action = SETUP_BACK;
        it->index = 0;
        strlcpy(it->title, "< Back", sizeof(it->title));
        strlcpy(it->subtitle, "Return to agents", sizeof(it->subtitle));
        it->accent = COLOR_MUTED;
    }

    for (int i = 0; i < s_setup_count; i++) {
        s_setup_rows[i] = make_card_row(s_setup_list, s_setup_items[i].accent,
                                        s_setup_items[i].title, s_setup_items[i].subtitle,
                                        NULL, setup_row_clicked, i);
    }

    if (!sd_store_has_wifi()) {
        lv_label_set_text(s_setup_status, "no wifi");
    } else if (!sd_client_wifi_connected()) {
        lv_label_set_text(s_setup_status, "wifi...");
    } else if (sd_client_is_scanning()) {
        lv_label_set_text(s_setup_status, "scanning");
    } else {
        lv_label_set_text_fmt(s_setup_status, "%d on LAN", disc.count);
    }

    lv_obj_update_layout(s_setup_list);
    if (!s_has_touch && s_setup_count > 0) {
        if (s_setup_sel >= s_setup_count) {
            s_setup_sel = 0;
        }
        select_setup_row(s_setup_sel, LV_ANIM_OFF);
    }
}

static void open_setup(void)
{
    s_setup_sel = 0;
    if (sd_client_wifi_connected()) {
        sd_client_request_scan();
    }
    rebuild_setup_list();
    lv_screen_load(s_setup_screen);
}

static void build_setup_screen(void)
{
    s_setup_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_setup_screen, lv_color_hex(COLOR_BG), 0);
    lv_obj_clear_flag(s_setup_screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = make_label(s_setup_screen, "Connect to PC", &sd_font_14, COLOR_TEXT);
    lv_obj_set_pos(title, 8, 5);

    s_setup_status = make_label(s_setup_screen, "", &sd_font_10, COLOR_MUTED);
    lv_obj_align(s_setup_status, LV_ALIGN_TOP_RIGHT, -8, 8);

    s_setup_list = lv_obj_create(s_setup_screen);
    lv_obj_remove_style_all(s_setup_list);
    lv_obj_set_pos(s_setup_list, 4, 26);
    lv_obj_set_size(s_setup_list, 232, s_has_touch ? 210 : 196);
    lv_obj_set_flex_flow(s_setup_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_setup_list, 4, 0);
    lv_obj_set_scroll_dir(s_setup_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_setup_list, LV_SCROLLBAR_MODE_AUTO);

    if (!s_has_touch) {
        lv_obj_t *hint = make_label(s_setup_screen, "1x: next  2x: back  hold: select",
                                    &sd_font_10, COLOR_MUTED);
        lv_obj_set_pos(hint, 6, 225);
    }
}

static void pair_cancel_clicked(lv_event_t *event)
{
    (void)event;
    sd_client_cancel_code_pair();
    open_setup();
}

static void build_pair_screen(void)
{
    s_pair_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_pair_screen, lv_color_hex(COLOR_BG), 0);
    lv_obj_clear_flag(s_pair_screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = make_label(s_pair_screen, "Pair a TV Code", &sd_font_14, COLOR_TEXT);
    lv_obj_set_pos(title, 8, 6);

    s_pair_pc_label = make_label(s_pair_screen, "", &sd_font_12, COLOR_MUTED);
    lv_obj_set_pos(s_pair_pc_label, 8, 28);
    lv_obj_set_width(s_pair_pc_label, 224);
    lv_label_set_long_mode(s_pair_pc_label, LV_LABEL_LONG_DOT);

    lv_obj_t *box = lv_obj_create(s_pair_screen);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 10, 62);
    lv_obj_set_size(box, 220, 52);
    lv_obj_set_style_bg_color(box, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 8, 0);
    lv_obj_set_style_border_color(box, lv_color_hex(COLOR_BLUE), 0);
    lv_obj_set_style_border_width(box, 2, 0);
    s_pair_code_label = make_label(box, "...", &sd_font_20, COLOR_TEXT);
    lv_obj_center(s_pair_code_label);

    s_pair_instr_label = make_label(s_pair_screen, "SUPER DESKTOP -> Pair a TV",
                                    &sd_font_12, COLOR_BLUE);
    lv_obj_align(s_pair_instr_label, LV_ALIGN_TOP_MID, 0, 126);

    s_pair_status_label = make_label(s_pair_screen, "", &sd_font_12, COLOR_AMBER);
    lv_obj_set_width(s_pair_status_label, 224);
    lv_label_set_long_mode(s_pair_status_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_pair_status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_pair_status_label, LV_ALIGN_TOP_MID, 0, 150);

    if (s_has_touch) {
        s_pair_cancel_btn = lv_obj_create(s_pair_screen);
        lv_obj_remove_style_all(s_pair_cancel_btn);
        lv_obj_set_size(s_pair_cancel_btn, 100, 32);
        lv_obj_align(s_pair_cancel_btn, LV_ALIGN_BOTTOM_MID, 0, -10);
        lv_obj_set_style_bg_color(s_pair_cancel_btn, lv_color_hex(COLOR_CARD), 0);
        lv_obj_set_style_bg_opa(s_pair_cancel_btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(s_pair_cancel_btn, 6, 0);
        lv_obj_add_flag(s_pair_cancel_btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_pair_cancel_btn, pair_cancel_clicked, LV_EVENT_CLICKED, NULL);
        lv_obj_t *lbl = make_label(s_pair_cancel_btn, "Cancel", &sd_font_12, COLOR_TEXT);
        lv_obj_center(lbl);
    } else {
        lv_obj_t *hint = make_label(s_pair_screen, "2x / hold: cancel",
                                    &sd_font_10, COLOR_MUTED);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);
    }
}

static void wifi_cancel_clicked(lv_event_t *event)
{
    (void)event;
    if (sd_store_has_wifi()) {
        sd_client_exit_wifi_setup();
        open_setup();
    }
}

static void build_wifi_screen(void)
{
    s_wifi_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_wifi_screen, lv_color_hex(COLOR_BG), 0);
    lv_obj_clear_flag(s_wifi_screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = make_label(s_wifi_screen, "Wi-Fi Setup", &sd_font_14, COLOR_TEXT);
    lv_obj_set_pos(title, 8, 5);

    s_wifi_status_label = make_label(s_wifi_screen, "portal", &sd_font_10, COLOR_AMBER);
    lv_obj_align(s_wifi_status_label, LV_ALIGN_TOP_RIGHT, -8, 8);

    lv_obj_t *qr_frame = lv_obj_create(s_wifi_screen);
    lv_obj_remove_style_all(qr_frame);
    lv_obj_set_size(qr_frame, 130, 130);
    lv_obj_align(qr_frame, LV_ALIGN_TOP_MID, 0, 28);
    lv_obj_set_style_bg_color(qr_frame, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(qr_frame, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(qr_frame, 6, 0);

    s_wifi_qr = lv_qrcode_create(qr_frame);
    lv_qrcode_set_size(s_wifi_qr, 118);
    lv_qrcode_set_dark_color(s_wifi_qr, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(s_wifi_qr, lv_color_hex(0xFFFFFF));
    lv_obj_center(s_wifi_qr);

    s_wifi_ssid_label = make_label(s_wifi_screen, "", &sd_font_12, COLOR_TEXT);
    lv_obj_align(s_wifi_ssid_label, LV_ALIGN_TOP_MID, 0, 164);

    s_wifi_url_label = make_label(s_wifi_screen, "Open: http://192.168.4.1",
                                  &sd_font_12, COLOR_BLUE);
    lv_obj_align(s_wifi_url_label, LV_ALIGN_TOP_MID, 0, 183);

    if (s_has_touch) {
        s_wifi_cancel_btn = lv_obj_create(s_wifi_screen);
        lv_obj_remove_style_all(s_wifi_cancel_btn);
        lv_obj_set_size(s_wifi_cancel_btn, 100, 28);
        lv_obj_align(s_wifi_cancel_btn, LV_ALIGN_BOTTOM_MID, 0, -6);
        lv_obj_set_style_bg_color(s_wifi_cancel_btn, lv_color_hex(COLOR_CARD), 0);
        lv_obj_set_style_bg_opa(s_wifi_cancel_btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(s_wifi_cancel_btn, 6, 0);
        lv_obj_add_flag(s_wifi_cancel_btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_wifi_cancel_btn, wifi_cancel_clicked, LV_EVENT_CLICKED, NULL);
        lv_obj_t *lbl = make_label(s_wifi_cancel_btn, "Cancel", &sd_font_12, COLOR_TEXT);
        lv_obj_center(lbl);
    } else {
        s_wifi_hint_label = make_label(s_wifi_screen, "", &sd_font_10, COLOR_MUTED);
        lv_obj_align(s_wifi_hint_label, LV_ALIGN_BOTTOM_MID, 0, -6);
    }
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
    if (s_list_row_count > 0) {
        select_row((s_selected + 1) % s_list_row_count, LV_ANIM_ON);
    }
}

static void send_reply(void)
{
    if (strcmp(s_replies[s_reply], "< Back") == 0) {
        return_to_list();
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

static button_event_t button_update(button_t *btn, bool now_down, int64_t now_ms)
{
    if (now_down && !btn->down) {
        btn->down = true;
        btn->held = false;
        btn->press_ms = now_ms;
        return btn->pending_clicks == 0 ? BTN_EVT_PRESS_DOWN : BTN_EVT_NONE;
    }
    if (now_down && !btn->held && now_ms - btn->press_ms >= BUTTON_HOLD_MS) {
        btn->held = true;
        btn->pending_clicks = 0;
        return BTN_EVT_HOLD_START;
    }
    if (!now_down && btn->down) {
        btn->down = false;
        if (btn->held) {
            btn->held = false;
            return BTN_EVT_HOLD_RELEASE;
        }
        if (now_ms - btn->press_ms < BUTTON_DEBOUNCE_MS) {
            return BTN_EVT_SHORT_RELEASE;
        }
        if (btn->pending_clicks == 1) {
            btn->pending_clicks = 0;
            return BTN_EVT_DOUBLE_CLICK;
        }
        btn->pending_clicks = 1;
        btn->release_ms = now_ms;
        return BTN_EVT_SHORT_RELEASE;
    }
    if (!now_down && btn->pending_clicks == 1 && now_ms - btn->release_ms >= BUTTON_DOUBLE_MS) {
        btn->pending_clicks = 0;
        return BTN_EVT_CLICK;
    }
    return BTN_EVT_NONE;
}

static void button_poll(void)
{
    static button_t s_boot_btn;
    static bool recording;
    static int shown_sec = -1;
    bool now_down = gpio_get_level(BOARD_PIN_BOOT_BUTTON) == 0;

    if (s_ignore_until_release) {
        if (!now_down) {
            s_ignore_until_release = false;
        }
        return;
    }

    int64_t now = esp_timer_get_time() / 1000;
    lv_obj_t *active = lv_screen_active();
    bool on_list = (active == s_list_screen);
    bool on_detail = (active == s_detail_screen);
    bool on_setup = (active == s_setup_screen);
    bool on_pair = (active == s_pair_screen);
    bool on_wifi = (active == s_wifi_screen);
    bool on_setup_row = on_list && (s_selected == s_shown.count);

    switch (button_update(&s_boot_btn, now_down, now)) {
    case BTN_EVT_PRESS_DOWN:
        if (on_list && !on_setup_row && audio_ready() && s_shown.count > 0 && !audio_playing()) {
            audio_record_start();
            recording = true;
            shown_sec = -1;
        }
        break;
    case BTN_EVT_SHORT_RELEASE:
        if (recording) {
            audio_record_cancel();
            recording = false;
        }
        break;
    case BTN_EVT_CLICK:
        if (on_list) {
            next_row();
        } else if (on_detail) {
            s_reply = (s_reply + 1) % REPLY_COUNT;
            update_reply();
        } else if (on_setup && s_setup_count > 0) {
            select_setup_row((s_setup_sel + 1) % s_setup_count, LV_ANIM_ON);
        }
        break;
    case BTN_EVT_DOUBLE_CLICK:
        if (on_list) {
            if (on_setup_row) {
                open_setup();
            } else if (s_shown.count > 0 && s_selected >= 0 && s_selected < s_shown.count) {
                open_detail(&s_shown.agents[s_selected]);
            }
        } else if (on_detail) {
            return_to_list();
        } else if (on_setup) {
            if (sd_client_paired()) {
                return_to_list();
            } else if (sd_client_wifi_connected()) {
                sd_client_request_scan();
                rebuild_setup_list();
            }
        } else if (on_pair) {
            sd_client_cancel_code_pair();
            open_setup();
        } else if (on_wifi && sd_store_has_wifi()) {
            sd_client_exit_wifi_setup();
            open_setup();
        }
        break;
    case BTN_EVT_HOLD_START:
        if (on_list) {
            if (on_setup_row) {
                open_setup();
            } else if (!recording && audio_ready() && s_shown.count > 0 && !audio_playing()) {
                audio_record_start();
                recording = true;
                shown_sec = -1;
            } else if (!recording) {
                const char *msg = audio_playing() ? "speaking..."
                                  : (s_shown.count == 0 ? "no session" : "no microphone");
                voice_bar(msg, COLOR_MUTED);
            }
        } else if (on_detail) {
            send_reply();
        } else if (on_setup) {
            activate_setup_item(s_setup_sel);
        } else if (on_pair) {
            sd_client_cancel_code_pair();
            open_setup();
        } else if (on_wifi && sd_store_has_wifi()) {
            sd_client_exit_wifi_setup();
            open_setup();
        }
        break;
    case BTN_EVT_HOLD_RELEASE:
        if (recording) {
            voice_send();
            recording = false;
        }
        break;
    case BTN_EVT_NONE:
        break;
    }

    if (s_boot_btn.held && recording) {
        int seconds = audio_record_seconds();
        if (seconds != shown_sec) {
            shown_sec = seconds;
            char text[48];
            snprintf(text, sizeof(text), "listening  %ds", seconds);
            voice_bar(text, COLOR_RED);
        }
    }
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
    char finished[SD_NAME_LEN];
    if (sd_client_take_finished_notice(finished, sizeof(finished)) &&
        !playing && strcmp(state, "sending") != 0) {
        char msg[SD_NAME_LEN + 16];
        snprintf(msg, sizeof(msg), "%s · finished", finished);
        voice_bar(msg, COLOR_BLUE);
        hide_at = now + 3500;
    }
    if (hide_at != 0 && now >= hide_at) {
        hide_at = 0;
        voice_bar(NULL, 0);
    }
}

static void poll_setup_and_pairing_screens(void)
{
    static bool last_wifi = false;
    static bool last_scanning = false;
    static int last_disc_count = -1;
    static int last_saved_count = -1;
    static sd_pair_phase_t last_pair_phase = SD_PAIR_IDLE;
    static int last_pair_sec = -1;
    static char last_pair_msg[64] = "";

    lv_obj_t *active = lv_screen_active();
    bool wifi = sd_client_wifi_connected();

    if (active == s_setup_screen) {
        bool scanning = sd_client_is_scanning();
        sd_discovered_list_t disc;
        sd_client_get_discovered(&disc);
        int saved_count = sd_store_pc_count();
        if (wifi && !last_wifi && !scanning && disc.count == 0) {
            sd_client_request_scan();
        }
        if (wifi != last_wifi || scanning != last_scanning ||
            disc.count != last_disc_count || saved_count != last_saved_count) {
            last_wifi = wifi;
            last_scanning = scanning;
            last_disc_count = disc.count;
            last_saved_count = saved_count;
            rebuild_setup_list();
        }
    } else {
        last_wifi = wifi;
    }

    if (active == s_pair_screen) {
        sd_pair_status_t ps;
        sd_client_get_pair_status(&ps);
        if (ps.phase != last_pair_phase || ps.seconds_left != last_pair_sec ||
            strcmp(ps.message, last_pair_msg) != 0) {
            last_pair_phase = ps.phase;
            last_pair_sec = ps.seconds_left;
            strlcpy(last_pair_msg, ps.message, sizeof(last_pair_msg));

            lv_label_set_text(s_pair_code_label, ps.code[0] != '\0' ? ps.code : "...");
            if (ps.seconds_left > 0 &&
                (ps.phase == SD_PAIR_WAIT_OPEN || ps.phase == SD_PAIR_WAIT_CODE)) {
                lv_label_set_text_fmt(s_pair_status_label, "%s (%ds)",
                                      ps.message, ps.seconds_left);
            } else {
                lv_label_set_text(s_pair_status_label, ps.message);
            }
            uint32_t color = COLOR_AMBER;
            if (ps.phase == SD_PAIR_DONE) color = COLOR_GREEN;
            else if (ps.phase == SD_PAIR_FAILED) color = COLOR_RED;
            lv_obj_set_style_text_color(s_pair_status_label, lv_color_hex(color), 0);

            if (ps.phase == SD_PAIR_DONE) {
                return_to_list();
            }
        }
    } else {
        last_pair_phase = SD_PAIR_IDLE;
        last_pair_sec = -1;
        last_pair_msg[0] = '\0';
    }

    if (active == s_wifi_screen) {
        bool portal_up = sd_wifi_portal_active();
        if (portal_up) {
            s_wifi_saw_portal = true;
            lv_label_set_text(s_wifi_status_label, "portal");
            lv_obj_set_style_text_color(s_wifi_status_label, lv_color_hex(COLOR_AMBER), 0);
        } else if (s_wifi_saw_portal && sd_store_has_wifi()) {
            lv_label_set_text(s_wifi_status_label, wifi ? "connected" : "joining...");
            lv_obj_set_style_text_color(s_wifi_status_label,
                                        lv_color_hex(wifi ? COLOR_GREEN : COLOR_BLUE), 0);
            if (s_wifi_hint_label != NULL) {
                lv_label_set_text(s_wifi_hint_label, "2x / hold: setup");
            }
            if (wifi) {
                s_wifi_saw_portal = false;
                if (sd_client_paired()) {
                    return_to_list();
                } else {
                    open_setup();
                }
            }
        }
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
                    refresh_list_header();
                    rebuild_list();
                }
            }
        }

        const char *state = sd_client_state();
        if (strcmp(state, s_last_state) != 0) {
            strlcpy(s_last_state, state, sizeof(s_last_state));
            lv_label_set_text(s_status_label, state);
            if (strcmp(state, "unauthorized") == 0 && lv_screen_active() == s_list_screen) {
                rebuild_list();
            }
        }

        poll_setup_and_pairing_screens();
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
    bool boot_hold_setup = false;
    if (!has_touch) {
        gpio_config_t button = {
            .pin_bit_mask = 1ULL << BOARD_PIN_BOOT_BUTTON,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
        };
        gpio_config(&button);
        if (gpio_get_level(BOARD_PIN_BOOT_BUTTON) == 0) {
            int held_ticks = 0;
            while (held_ticks < 7 && gpio_get_level(BOARD_PIN_BOOT_BUTTON) == 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
                held_ticks++;
            }
            if (held_ticks >= 7) {
                boot_hold_setup = true;
                s_ignore_until_release = true;
            }
        }
    }

    s_lock = xSemaphoreCreateMutex();
    build_list_screen();
    build_detail_screen();
    build_setup_screen();
    build_pair_screen();
    build_wifi_screen();

    s_voice_bar = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_voice_bar);
    lv_obj_set_size(s_voice_bar, 240, 30);
    lv_obj_align(s_voice_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_voice_bar, LV_OPA_COVER, 0);
    s_voice_label = make_label(s_voice_bar, "", &sd_font_14, COLOR_TEXT);
    lv_obj_center(s_voice_label);
    lv_obj_add_flag(s_voice_bar, LV_OBJ_FLAG_HIDDEN);

    refresh_list_header();
    rebuild_list();

    sd_pc_profile_t active_pc;
    bool has_paired_pc = sd_store_get_active_pc(&active_pc) && active_pc.token[0] != '\0';

    if (!sd_store_has_wifi()) {
        open_wifi_setup();
    } else if (boot_hold_setup || (!has_paired_pc && CONFIG_SD_PAIR_SECRET[0] == '\0')) {
        open_setup();
    } else {
        lv_screen_load(s_list_screen);
    }

    sd_client_start(on_snapshot);
    xTaskCreate(ui_task, "ui", 10240, NULL, 5, NULL);
}
