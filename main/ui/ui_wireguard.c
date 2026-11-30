/**
 * @file ui_wireguard.c
 * @brief WireGuard peer form. Saved values persist through wireguard_manager.
 */
#include "ui_wireguard.h"

#include "hw/tab5_keyboard.h"
#include "ui_hw_textarea_input.h"
#include "wireguard_manager.h"

#include "esp_log.h"
#include "esp_wireguard_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ui_wg";

#define COLOR_BG       lv_color_hex(0x111827)
#define COLOR_PANEL    lv_color_hex(0x1F2937)
#define COLOR_BORDER   lv_color_hex(0x334155)
#define COLOR_TEXT     lv_color_hex(0xE5E7EB)
#define COLOR_TEXT_SUB lv_color_hex(0x94A3B8)
#define COLOR_PRIMARY  lv_color_hex(0x2563EB)
#define COLOR_DANGER   lv_color_hex(0xDC2626)
#define COLOR_MUTED    lv_color_hex(0x475569)
#define COLOR_INPUT    lv_color_hex(0x020617)

#define WG_FIELD_COUNT 7

static lv_obj_t *s_overlay;
static lv_obj_t *s_panel;
static lv_obj_t *s_scroll;
static lv_obj_t *s_hint;
static lv_obj_t *s_public;
static lv_obj_t *s_kb;
static lv_obj_t *s_fields[WG_FIELD_COUNT];
static lv_obj_t *s_active;
static lv_timer_t *s_refresh_timer;
static lv_timer_t *s_hw_timer;
static bool s_hw_present;

enum {
    FIELD_ENDPOINT = 0,
    FIELD_PORT,
    FIELD_PEER_KEY,
    FIELD_PRIVATE_KEY,
    FIELD_LOCAL_IP,
    FIELD_PEER_IP,
    FIELD_KEEPALIVE,
};

static void set_hint(const char *text, lv_color_t color)
{
    if (!s_hint) {
        return;
    }
    lv_label_set_text(s_hint, TRS(text ? text : ""));
    lv_obj_set_style_text_color(s_hint, color, 0);
}

static void refresh_public_key(void)
{
    char pub[WG_KEY_LEN];
    const char *priv = s_fields[FIELD_PRIVATE_KEY] ? lv_textarea_get_text(s_fields[FIELD_PRIVATE_KEY]) : "";

    if (!s_public) {
        return;
    }
    if (esp_wireguard_public_key(priv, pub, sizeof(pub)) == ESP_OK) {
        lv_label_set_text(s_public, pub);
    } else {
        lv_label_set_text(s_public, "-");
    }
}

static const char *state_name(wg_state_t state)
{
    switch (state) {
    case WG_STATE_UP:
        return "已连接";
    case WG_STATE_CONNECTING:
        return "正在握手";
    case WG_STATE_WAITING_TIME:
        return "等待时间同步";
    case WG_STATE_FAILED:
        return "连接失败";
    case WG_STATE_IDLE:
        return "已保存";
    default:
        return "未配置";
    }
}

static void refresh_status(void)
{
    wg_status_t status;
    char heartbeat[160];
    char line[220];

    if (!s_hint) {
        return;
    }
    wireguard_manager_get_status(&status);
    wireguard_manager_format_heartbeat(&status, heartbeat, sizeof(heartbeat));
    snprintf(line, sizeof(line), "%s · %s", state_name(status.state), heartbeat);
    lv_label_set_text(s_hint, line);
    if (status.state == WG_STATE_UP) {
        lv_obj_set_style_text_color(s_hint, lv_color_hex(0x4ADE80), 0);
    } else if (status.state == WG_STATE_FAILED) {
        lv_obj_set_style_text_color(s_hint, lv_color_hex(0xF87171), 0);
    } else {
        lv_obj_set_style_text_color(s_hint, COLOR_TEXT_SUB, 0);
    }
}

static void hide_keyboard(void)
{
    if (!s_kb) {
        return;
    }
    lv_keyboard_set_textarea(s_kb, NULL);
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
}

static void show_keyboard(lv_obj_t *ta)
{
    bool numeric;

    s_active = ta;
    if (!ta) {
        hide_keyboard();
        return;
    }
    if (s_hw_present || !s_kb) {
        hide_keyboard();
        if (s_scroll) {
            lv_obj_scroll_to_view(ta, LV_ANIM_OFF);
        }
        return;
    }
    numeric = (ta == s_fields[FIELD_PORT] || ta == s_fields[FIELD_KEEPALIVE] ||
               ta == s_fields[FIELD_LOCAL_IP] || ta == s_fields[FIELD_PEER_IP]);
    lv_keyboard_set_mode(s_kb, numeric ? LV_KEYBOARD_MODE_NUMBER : LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_textarea(s_kb, ta);
    lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_kb);
    if (s_scroll) {
        lv_obj_scroll_to_view(ta, LV_ANIM_OFF);
    }
}

static void destroy_overlay(void)
{
    if (s_refresh_timer) {
        lv_timer_del(s_refresh_timer);
        s_refresh_timer = NULL;
    }
    if (s_hw_timer) {
        lv_timer_del(s_hw_timer);
        s_hw_timer = NULL;
    }
    if (s_hw_present) {
        tab5_keyboard_deinit();
        s_hw_present = false;
    }
    if (s_overlay) {
        lv_obj_del(s_overlay);
    }
    s_overlay = NULL;
    s_panel = NULL;
    s_scroll = NULL;
    s_hint = NULL;
    s_public = NULL;
    s_kb = NULL;
    s_active = NULL;
    memset(s_fields, 0, sizeof(s_fields));
}

static void on_close(lv_event_t *e)
{
    (void)e;
    destroy_overlay();
}

static void on_overlay_click(lv_event_t *e)
{
    if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
        destroy_overlay();
    }
}

static bool field_text(int index, char *dst, size_t len)
{
    const char *text = s_fields[index] ? lv_textarea_get_text(s_fields[index]) : "";
    if (!dst || len == 0) {
        return false;
    }
    strlcpy(dst, text ? text : "", len);
    return dst[0] != '\0';
}

static bool parse_u16(const char *text, uint16_t *out, uint16_t fallback, bool allow_zero)
{
    char *end = NULL;
    unsigned long value;

    if (!text || text[0] == '\0') {
        *out = fallback;
        return true;
    }
    value = strtoul(text, &end, 10);
    if (!end || *end != '\0' || value > 65535UL) {
        return false;
    }
    if (value == 0 && !allow_zero) {
        return false;
    }
    *out = (uint16_t)value;
    return true;
}

static void on_save(lv_event_t *e)
{
    wg_profile_t profile;
    esp_err_t err;
    char port_text[8];
    char keep_text[8];

    (void)e;
    memset(&profile, 0, sizeof(profile));
    field_text(FIELD_ENDPOINT, profile.endpoint, sizeof(profile.endpoint));
    field_text(FIELD_PEER_KEY, profile.peer_public_key, sizeof(profile.peer_public_key));
    field_text(FIELD_PRIVATE_KEY, profile.private_key, sizeof(profile.private_key));
    field_text(FIELD_LOCAL_IP, profile.local_ip, sizeof(profile.local_ip));
    field_text(FIELD_PEER_IP, profile.peer_ip, sizeof(profile.peer_ip));
    field_text(FIELD_PORT, port_text, sizeof(port_text));
    field_text(FIELD_KEEPALIVE, keep_text, sizeof(keep_text));
    if (!parse_u16(port_text, &profile.port, 51820, false) ||
        !parse_u16(keep_text, &profile.keepalive_sec, 25, true)) {
        set_hint("端口或心跳秒数无效", lv_color_hex(0xF87171));
        return;
    }
    profile.auto_connect = true;
    err = wireguard_manager_save_and_connect(&profile);
    memset(&profile, 0, sizeof(profile));
    if (err != ESP_OK) {
        set_hint("请检查服务器、密钥和双方 IP", lv_color_hex(0xF87171));
        return;
    }
    set_hint("已保存，正在连接", COLOR_TEXT_SUB);
}

static void on_disconnect(lv_event_t *e)
{
    (void)e;
    wireguard_manager_disconnect();
    set_hint("已断开", COLOR_TEXT_SUB);
}

static void on_clear(lv_event_t *e)
{
    (void)e;
    wireguard_manager_clear();
    if (s_fields[FIELD_ENDPOINT]) lv_textarea_set_text(s_fields[FIELD_ENDPOINT], "");
    if (s_fields[FIELD_PORT]) lv_textarea_set_text(s_fields[FIELD_PORT], "51820");
    if (s_fields[FIELD_PEER_KEY]) lv_textarea_set_text(s_fields[FIELD_PEER_KEY], "");
    if (s_fields[FIELD_PRIVATE_KEY]) lv_textarea_set_text(s_fields[FIELD_PRIVATE_KEY], "");
    if (s_fields[FIELD_LOCAL_IP]) lv_textarea_set_text(s_fields[FIELD_LOCAL_IP], "");
    if (s_fields[FIELD_PEER_IP]) lv_textarea_set_text(s_fields[FIELD_PEER_IP], "");
    if (s_fields[FIELD_KEEPALIVE]) lv_textarea_set_text(s_fields[FIELD_KEEPALIVE], "25");
    refresh_public_key();
    set_hint("已清除保存的配置", COLOR_TEXT_SUB);
}

static void on_generate(lv_event_t *e)
{
    char key[WG_KEY_LEN];

    (void)e;
    if (esp_wireguard_generate_private_key(key, sizeof(key)) != ESP_OK) {
        set_hint("生成私钥失败", lv_color_hex(0xF87171));
        return;
    }
    lv_textarea_set_text(s_fields[FIELD_PRIVATE_KEY], key);
    memset(key, 0, sizeof(key));
    refresh_public_key();
    set_hint("已生成新的本机密钥，保存后才会写入", COLOR_TEXT_SUB);
}

static void on_private_changed(lv_event_t *e)
{
    (void)e;
    refresh_public_key();
}

static void on_focus(lv_event_t *e)
{
    show_keyboard(lv_event_get_target(e));
}

static void on_keyboard_ready(lv_event_t *e)
{
    (void)e;
    hide_keyboard();
}

static void focus_next(int step)
{
    int i;
    int current = 0;
    lv_obj_t *next;

    for (i = 0; i < WG_FIELD_COUNT; i++) {
        if (s_fields[i] == s_active) {
            current = i;
            break;
        }
    }
    current = (current + step + WG_FIELD_COUNT) % WG_FIELD_COUNT;
    next = s_fields[current];
    if (!next) {
        return;
    }
    if (s_active && s_active != next) {
        lv_obj_clear_state(s_active, LV_STATE_FOCUSED);
    }
    lv_obj_add_state(next, LV_STATE_FOCUSED);
    show_keyboard(next);
}

static bool handle_hw_key(ui_hw_textarea_key_t key)
{
    if (!s_active) {
        return false;
    }
    switch (key) {
    case UI_HW_TEXTAREA_KEY_ENTER:
    case UI_HW_TEXTAREA_KEY_ESCAPE:
        hide_keyboard();
        s_active = NULL;
        return true;
    case UI_HW_TEXTAREA_KEY_TAB:
    case UI_HW_TEXTAREA_KEY_DOWN:
        focus_next(1);
        return true;
    case UI_HW_TEXTAREA_KEY_UP:
        focus_next(-1);
        return true;
    default:
        return ui_hw_textarea_apply_edit_key(s_active, key);
    }
}

static void insert_hw_text(const char *txt, size_t len, uint8_t modifier)
{
    ui_hw_textarea_key_t key = UI_HW_TEXTAREA_KEY_NONE;
    size_t i;

    if (!s_active || !txt || len == 0) {
        return;
    }
    if (ui_hw_textarea_parse_key(txt, len, &key) && handle_hw_key(key)) {
        return;
    }
    if (ui_hw_textarea_modifier_blocks_text(modifier)) {
        return;
    }
    for (i = 0; i < len; i++) {
        char ch = txt[i];
        if (ch == '\r' || ch == '\n') {
            hide_keyboard();
            s_active = NULL;
        } else if (ch == '\t') {
            focus_next(1);
        } else if (ch == '\b' || (uint8_t)ch == 0x7f) {
            lv_textarea_delete_char(s_active);
        } else if ((uint8_t)ch >= 0x20) {
            lv_textarea_add_char(s_active, (uint32_t)(uint8_t)ch);
        }
    }
}

static void hw_timer_cb(lv_timer_t *timer)
{
    static uint32_t last_probe;
    uint32_t now;
    int i;

    (void)timer;
    if (!s_hw_present) {
        now = lv_tick_get();
        if (last_probe == 0 || now - last_probe >= 1000) {
            last_probe = now;
            if (tab5_keyboard_init() == ESP_OK) {
                s_hw_present = true;
                hide_keyboard();
                ESP_LOGI(TAG, "Physical keyboard detected");
            }
        }
        return;
    }
    for (i = 0; i < 8; i++) {
        tab5_keyboard_event_t evt;
        esp_err_t err = tab5_keyboard_read_event(&evt);
        if (err == ESP_ERR_NOT_FOUND) {
            break;
        }
        if (err != ESP_OK) {
            s_hw_present = false;
            tab5_keyboard_deinit();
            break;
        }
        insert_hw_text(evt.chars, evt.length, evt.modifier);
    }
}

static void refresh_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    refresh_status();
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, lv_color_t bg, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *label = lv_label_create(btn);

    lv_obj_set_height(btn, 48);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_label_set_text(label, TRS(text));
    lv_obj_set_style_text_font(label, &APP_FONT, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_center(label);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

static lv_obj_t *make_field(lv_obj_t *parent, const char *title, const char *accepted, int max_len, bool one_line)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_t *label = lv_label_create(row);
    lv_obj_t *ta = lv_textarea_create(row);

    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_set_width(label, 150);
    lv_label_set_text(label, TRS(title));
    lv_obj_set_style_text_font(label, &APP_FONT, 0);
    lv_obj_set_style_text_color(label, COLOR_TEXT_SUB, 0);

    lv_obj_set_flex_grow(ta, 1);
    lv_obj_set_height(ta, 48);
    lv_textarea_set_one_line(ta, one_line);
    lv_textarea_set_max_length(ta, (uint32_t)max_len);
    if (accepted) {
        lv_textarea_set_accepted_chars(ta, accepted);
    }
    lv_obj_set_style_bg_color(ta, COLOR_INPUT, 0);
    lv_obj_set_style_border_color(ta, COLOR_BORDER, 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_radius(ta, 10, 0);
    lv_obj_set_style_text_font(ta, &APP_FONT, 0);
    lv_obj_set_style_text_color(ta, COLOR_TEXT, 0);
    lv_obj_set_style_pad_left(ta, 10, 0);
    lv_obj_set_style_pad_right(ta, 10, 0);
    lv_obj_add_event_cb(ta, on_focus, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(ta, on_focus, LV_EVENT_CLICKED, NULL);
    return ta;
}

static void load_saved_profile(void)
{
    wg_profile_t profile;
    char port[8];
    char keep[8];

    lv_textarea_set_text(s_fields[FIELD_PORT], "51820");
    lv_textarea_set_text(s_fields[FIELD_KEEPALIVE], "25");
    if (wireguard_manager_get_profile(&profile) != ESP_OK) {
        refresh_public_key();
        return;
    }
    lv_textarea_set_text(s_fields[FIELD_ENDPOINT], profile.endpoint);
    snprintf(port, sizeof(port), "%u", (unsigned)profile.port);
    lv_textarea_set_text(s_fields[FIELD_PORT], port);
    lv_textarea_set_text(s_fields[FIELD_PEER_KEY], profile.peer_public_key);
    lv_textarea_set_text(s_fields[FIELD_PRIVATE_KEY], profile.private_key);
    lv_textarea_set_text(s_fields[FIELD_LOCAL_IP], profile.local_ip);
    lv_textarea_set_text(s_fields[FIELD_PEER_IP], profile.peer_ip);
    snprintf(keep, sizeof(keep), "%u", (unsigned)profile.keepalive_sec);
    lv_textarea_set_text(s_fields[FIELD_KEEPALIVE], keep);
    memset(&profile, 0, sizeof(profile));
    refresh_public_key();
}

void ui_wireguard_create(lv_obj_t *parent)
{
    lv_obj_t *header;
    lv_obj_t *title;
    lv_obj_t *close_btn;
    lv_obj_t *priv_row;
    lv_obj_t *pub_row;
    lv_obj_t *pub_title;
    lv_obj_t *gen_btn;
    lv_obj_t *actions;
    lv_coord_t panel_w;
    lv_coord_t panel_h;
    const char *key_chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=";
    const char *ip_chars = "0123456789.";

    if (!parent) {
        parent = lv_scr_act();
    }
    if (s_overlay) {
        destroy_overlay();
    }

    s_overlay = lv_obj_create(parent);
    lv_obj_null_on_delete(&s_overlay);
    lv_obj_set_size(s_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_70, 0);
    lv_obj_set_style_border_opa(s_overlay, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(s_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_overlay, 0, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_overlay, on_overlay_click, LV_EVENT_CLICKED, NULL);

    panel_w = lv_display_get_horizontal_resolution(NULL) - 80;
    panel_h = lv_display_get_vertical_resolution(NULL) - 80;
    if (panel_w > 1080) panel_w = 1080;
    if (panel_h > 640) panel_h = 640;

    s_panel = lv_obj_create(s_overlay);
    lv_obj_set_size(s_panel, panel_w, panel_h);
    lv_obj_center(s_panel);
    lv_obj_set_style_bg_color(s_panel, COLOR_PANEL, 0);
    lv_obj_set_style_bg_opa(s_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_panel, COLOR_BORDER, 0);
    lv_obj_set_style_border_width(s_panel, 1, 0);
    lv_obj_set_style_radius(s_panel, 18, 0);
    lv_obj_set_style_pad_all(s_panel, 16, 0);
    lv_obj_set_style_pad_row(s_panel, 10, 0);
    lv_obj_set_flex_flow(s_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(s_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_panel, LV_OBJ_FLAG_CLICKABLE);

    header = lv_obj_create(s_panel);
    lv_obj_set_width(header, LV_PCT(100));
    lv_obj_set_height(header, 48);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    title = lv_label_create(header);
    lv_label_set_text(title, TRS("WireGuard"));
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, COLOR_TEXT, 0);

    close_btn = make_button(header, "关闭", COLOR_MUTED, on_close);
    lv_obj_set_width(close_btn, 96);

    s_hint = lv_label_create(s_panel);
    lv_obj_set_width(s_hint, LV_PCT(100));
    lv_label_set_long_mode(s_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_hint, &APP_FONT, 0);
    lv_obj_set_style_text_color(s_hint, COLOR_TEXT_SUB, 0);

    s_scroll = lv_obj_create(s_panel);
    lv_obj_set_width(s_scroll, LV_PCT(100));
    lv_obj_set_flex_grow(s_scroll, 1);
    lv_obj_set_style_bg_color(s_scroll, COLOR_BG, 0);
    lv_obj_set_style_border_color(s_scroll, COLOR_BORDER, 0);
    lv_obj_set_style_border_width(s_scroll, 1, 0);
    lv_obj_set_style_radius(s_scroll, 12, 0);
    lv_obj_set_style_pad_all(s_scroll, 12, 0);
    lv_obj_set_style_pad_row(s_scroll, 10, 0);
    lv_obj_set_flex_flow(s_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_scroll, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(s_scroll, LV_DIR_VER);

    s_fields[FIELD_ENDPOINT] = make_field(s_scroll, "服务器", NULL, WG_ENDPOINT_LEN - 1, true);
    s_fields[FIELD_PORT] = make_field(s_scroll, "端口", "0123456789", 5, true);
    s_fields[FIELD_PEER_KEY] = make_field(s_scroll, "对端公钥", key_chars, 44, true);

    s_fields[FIELD_PRIVATE_KEY] = make_field(s_scroll, "本机私钥", key_chars, 44, true);
    priv_row = lv_obj_get_parent(s_fields[FIELD_PRIVATE_KEY]);
    gen_btn = make_button(priv_row, "生成", COLOR_PRIMARY, on_generate);
    lv_obj_set_width(gen_btn, 96);
    lv_obj_add_event_cb(s_fields[FIELD_PRIVATE_KEY], on_private_changed, LV_EVENT_VALUE_CHANGED, NULL);

    pub_row = lv_obj_create(s_scroll);
    lv_obj_set_width(pub_row, LV_PCT(100));
    lv_obj_set_height(pub_row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(pub_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(pub_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(pub_row, 0, 0);
    lv_obj_set_style_pad_column(pub_row, 12, 0);
    lv_obj_set_flex_flow(pub_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pub_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(pub_row, LV_OBJ_FLAG_SCROLLABLE);
    pub_title = lv_label_create(pub_row);
    lv_obj_set_width(pub_title, 150);
    lv_label_set_text(pub_title, TRS("本机公钥"));
    lv_obj_set_style_text_font(pub_title, &APP_FONT, 0);
    lv_obj_set_style_text_color(pub_title, COLOR_TEXT_SUB, 0);
    s_public = lv_label_create(pub_row);
    lv_obj_set_flex_grow(s_public, 1);
    lv_label_set_long_mode(s_public, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_public, "-");
    lv_obj_set_style_text_font(s_public, &APP_FONT, 0);
    lv_obj_set_style_text_color(s_public, COLOR_TEXT, 0);

    s_fields[FIELD_LOCAL_IP] = make_field(s_scroll, "本机 IP", ip_chars, 15, true);
    s_fields[FIELD_PEER_IP] = make_field(s_scroll, "对端 IP", ip_chars, 15, true);
    s_fields[FIELD_KEEPALIVE] = make_field(s_scroll, "心跳(秒)", "0123456789", 5, true);

    actions = lv_obj_create(s_panel);
    lv_obj_set_width(actions, LV_PCT(100));
    lv_obj_set_height(actions, 52);
    lv_obj_set_style_bg_opa(actions, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(actions, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(actions, 0, 0);
    lv_obj_set_style_pad_column(actions, 12, 0);
    lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(actions, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(actions, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_set_width(make_button(actions, "清除", COLOR_DANGER, on_clear), 120);
    lv_obj_set_width(make_button(actions, "断开", COLOR_MUTED, on_disconnect), 120);
    lv_obj_set_width(make_button(actions, "保存并连接", COLOR_PRIMARY, on_save), 180);

    s_kb = lv_keyboard_create(s_overlay);
    lv_obj_set_width(s_kb, LV_PCT(100));
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_kb, on_keyboard_ready, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_kb, on_keyboard_ready, LV_EVENT_CANCEL, NULL);

    load_saved_profile();
    refresh_status();
    s_refresh_timer = lv_timer_create(refresh_timer_cb, 1000, NULL);
    s_hw_timer = lv_timer_create(hw_timer_cb, 20, NULL);
}
