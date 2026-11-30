/**
 * @file ui_wireguard.c
 * @brief WireGuard peer form. Saved values persist through wireguard_manager.
 */
#include "ui_wireguard.h"

#include "hw/tab5_keyboard.h"
#include "storage/tf_card.h"
#include "storage/usb_storage.h"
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

#define WG_FIELD_COUNT 8

static lv_obj_t *s_overlay;
static lv_obj_t *s_panel;
static lv_obj_t *s_scroll;
static lv_obj_t *s_hint;
static lv_obj_t *s_public;
static lv_obj_t *s_kb;
static lv_obj_t *s_link_btn;
static lv_obj_t *s_io;
static lv_obj_t *s_fields[WG_FIELD_COUNT];
static lv_obj_t *s_active;
static lv_timer_t *s_refresh_timer;
static lv_timer_t *s_hw_timer;
static bool s_hw_present;
static bool s_io_export;
static uint32_t s_hint_hold_until;
static int s_edit_slot;
static lv_obj_t *s_slot_btns[WG_SLOT_COUNT];

enum {
    FIELD_ENDPOINT = 0,
    FIELD_PORT,
    FIELD_PEER_KEY,
    FIELD_PSK,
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
    s_hint_hold_until = lv_tick_get() + 4000;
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

static bool session_busy(wg_state_t state)
{
    return state == WG_STATE_UP || state == WG_STATE_CONNECTING || state == WG_STATE_WAITING_TIME;
}

static void sync_link_button(wg_state_t state)
{
    lv_obj_t *label;
    bool live;

    if (!s_link_btn) {
        return;
    }
    label = lv_obj_get_child(s_link_btn, 0);
    live = session_busy(state) && wireguard_manager_active_slot() == s_edit_slot;
    if (label) {
        lv_label_set_text(label, TRS(live ? "断开" : "连接"));
    }
    lv_obj_set_style_bg_color(s_link_btn, live ? COLOR_DANGER : COLOR_PRIMARY, 0);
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
    for (int i = 0; i < WG_SLOT_COUNT; ++i) {
        if (!s_slot_btns[i]) {
            continue;
        }
        lv_obj_set_style_bg_color(s_slot_btns[i],
                                  i == s_edit_slot ? COLOR_PRIMARY : COLOR_MUTED, 0);
    }
    sync_link_button(status.state);
    if (s_hint_hold_until != 0 && (int32_t)(s_hint_hold_until - lv_tick_get()) > 0) {
        return;
    }
    if (status.slot == s_edit_slot) {
        wireguard_manager_format_heartbeat(&status, heartbeat, sizeof(heartbeat));
        snprintf(line, sizeof(line), "wg%d · %s · %s", s_edit_slot, state_name(status.state), heartbeat);
    } else if (status.slot >= 0 && session_busy(status.state)) {
        snprintf(line, sizeof(line), "wg%d 未连接 · 当前隧道是 wg%d", s_edit_slot, status.slot);
    } else {
        snprintf(line, sizeof(line), "wg%d · %s", s_edit_slot,
                 wireguard_manager_slot_configured(s_edit_slot) ? "未连接" : "未配置");
    }
    lv_label_set_text(s_hint, line);
    if (status.slot == s_edit_slot && status.state == WG_STATE_UP) {
        lv_obj_set_style_text_color(s_hint, lv_color_hex(0x4ADE80), 0);
    } else if (status.slot == s_edit_slot && status.state == WG_STATE_FAILED) {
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
    s_link_btn = NULL;
    s_io = NULL;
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

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, lv_color_t bg, lv_event_cb_t cb);
static void load_saved_profile(void);

static bool read_form(wg_profile_t *profile)
{
    char port_text[8];
    char keep_text[8];

    memset(profile, 0, sizeof(*profile));
    field_text(FIELD_ENDPOINT, profile->endpoint, sizeof(profile->endpoint));
    field_text(FIELD_PEER_KEY, profile->peer_public_key, sizeof(profile->peer_public_key));
    field_text(FIELD_PSK, profile->preshared_key, sizeof(profile->preshared_key));
    field_text(FIELD_PRIVATE_KEY, profile->private_key, sizeof(profile->private_key));
    field_text(FIELD_LOCAL_IP, profile->local_ip, sizeof(profile->local_ip));
    field_text(FIELD_PEER_IP, profile->peer_ip, sizeof(profile->peer_ip));
    field_text(FIELD_PORT, port_text, sizeof(port_text));
    field_text(FIELD_KEEPALIVE, keep_text, sizeof(keep_text));
    if (!parse_u16(port_text, &profile->port, 51820, false) ||
        !parse_u16(keep_text, &profile->keepalive_sec, 25, true)) {
        set_hint("端口或心跳秒数无效", lv_color_hex(0xF87171));
        return false;
    }
    if (profile->preshared_key[0] && !wireguard_manager_valid_key(profile->preshared_key)) {
        set_hint("预共享密钥需为 44 位密钥，或留空", lv_color_hex(0xF87171));
        return false;
    }
    return true;
}

static void close_io_dialog(void)
{
    if (s_io) {
        lv_obj_del(s_io);
        s_io = NULL;
    }
}

static void on_save_only(lv_event_t *e)
{
    wg_profile_t profile;
    wg_profile_t saved;
    esp_err_t err;

    (void)e;
    if (!read_form(&profile)) {
        return;
    }
    if (wireguard_manager_get_slot(s_edit_slot, &saved) == ESP_OK) {
        profile.auto_connect = saved.auto_connect;
        memset(&saved, 0, sizeof(saved));
    }
    err = wireguard_manager_save_slot(s_edit_slot, &profile, false);
    memset(&profile, 0, sizeof(profile));
    if (err != ESP_OK) {
        set_hint("请检查服务器、密钥和双方 IP", lv_color_hex(0xF87171));
        return;
    }
    set_hint("已保存", COLOR_TEXT_SUB);
}

static void on_link(lv_event_t *e)
{
    wg_status_t status;
    wg_profile_t profile;
    esp_err_t err;

    (void)e;
    wireguard_manager_get_status(&status);
    if (session_busy(status.state) && status.slot == s_edit_slot) {
        wireguard_manager_disconnect();
        set_hint("已断开", COLOR_TEXT_SUB);
        sync_link_button(WG_STATE_IDLE);
        return;
    }
    if (!read_form(&profile)) {
        return;
    }
    profile.auto_connect = true;
    err = wireguard_manager_save_slot(s_edit_slot, &profile, true);
    memset(&profile, 0, sizeof(profile));
    if (err != ESP_OK) {
        set_hint("请检查服务器、密钥和双方 IP", lv_color_hex(0xF87171));
        return;
    }
    set_hint("已保存，正在连接", COLOR_TEXT_SUB);
    sync_link_button(WG_STATE_CONNECTING);
}

static void on_io_target(lv_event_t *e)
{
    const char *path = lv_event_get_user_data(e);
    char message[96];
    esp_err_t err;
    bool tf;

    if (!path) {
        return;
    }
    tf = strncmp(path, "/sdcard/", 8) == 0;
    if (tf && !tf_card_is_mounted()) {
        close_io_dialog();
        set_hint("未检测到 TF 卡", lv_color_hex(0xF87171));
        return;
    }
    if (!tf && !usb_storage_is_mounted()) {
        close_io_dialog();
        set_hint("未检测到 U 盘", lv_color_hex(0xF87171));
        return;
    }
    if (s_io_export) {
        wg_profile_t profile;
        if (!read_form(&profile)) {
            close_io_dialog();
            return;
        }
        err = wireguard_manager_export_profile(&profile, path, message, sizeof(message));
        memset(&profile, 0, sizeof(profile));
    } else {
        err = wireguard_manager_import_file(path, s_edit_slot, message, sizeof(message));
        if (err == ESP_OK) {
            load_saved_profile();
        }
    }
    close_io_dialog();
    set_hint(message[0] ? message : (err == ESP_OK ? "完成" : "操作失败"),
             err == ESP_OK ? COLOR_TEXT_SUB : lv_color_hex(0xF87171));
}

static void on_io_cancel(lv_event_t *e)
{
    (void)e;
    close_io_dialog();
}

static void show_io_dialog(bool export_mode)
{
    lv_obj_t *box;
    lv_obj_t *title;
    lv_obj_t *row;
    lv_obj_t *tf_btn;
    lv_obj_t *usb_btn;
    lv_obj_t *cancel;

    close_io_dialog();
    s_io_export = export_mode;
    s_io = lv_obj_create(s_overlay);
    lv_obj_set_size(s_io, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_io, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_io, LV_OPA_50, 0);
    lv_obj_set_style_border_opa(s_io, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(s_io, 0, 0);
    lv_obj_set_style_pad_all(s_io, 0, 0);
    lv_obj_add_flag(s_io, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_io, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_io, on_io_cancel, LV_EVENT_CLICKED, NULL);

    box = lv_obj_create(s_io);
    lv_obj_set_width(box, 460);
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, COLOR_PANEL, 0);
    lv_obj_set_style_border_color(box, COLOR_BORDER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 16, 0);
    lv_obj_set_style_pad_all(box, 16, 0);
    lv_obj_set_style_pad_row(box, 12, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);

    title = lv_label_create(box);
    lv_label_set_text(title, TRS(export_mode ? "导出到 wireguard.json" : "从 wireguard.json 导入"));
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, COLOR_TEXT, 0);

    row = lv_obj_create(box);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 52);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    tf_btn = make_button(row, "TF 卡", COLOR_PRIMARY, NULL);
    usb_btn = make_button(row, "U 盘", COLOR_PRIMARY, NULL);
    cancel = make_button(row, "取消", COLOR_MUTED, on_io_cancel);
    lv_obj_set_width(tf_btn, 120);
    lv_obj_set_width(usb_btn, 120);
    lv_obj_set_width(cancel, 96);
    lv_obj_add_event_cb(tf_btn, on_io_target, LV_EVENT_CLICKED, (void *)"/sdcard/wireguard.json");
    lv_obj_add_event_cb(usb_btn, on_io_target, LV_EVENT_CLICKED, (void *)"/usb0/wireguard.json");
}

static void on_export(lv_event_t *e)
{
    (void)e;
    show_io_dialog(true);
}

static void on_import(lv_event_t *e)
{
    (void)e;
    show_io_dialog(false);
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

static void on_generate_psk(lv_event_t *e)
{
    char key[WG_KEY_LEN];

    (void)e;
    if (wireguard_manager_generate_preshared_key(key, sizeof(key)) != ESP_OK) {
        set_hint("生成预共享密钥失败", lv_color_hex(0xF87171));
        return;
    }
    lv_textarea_set_text(s_fields[FIELD_PSK], key);
    memset(key, 0, sizeof(key));
    set_hint("已生成预共享密钥，保存后才会写入", COLOR_TEXT_SUB);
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
    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }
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

    lv_textarea_set_text(s_fields[FIELD_ENDPOINT], "");
    lv_textarea_set_text(s_fields[FIELD_PEER_KEY], "");
    lv_textarea_set_text(s_fields[FIELD_PSK], "");
    lv_textarea_set_text(s_fields[FIELD_PRIVATE_KEY], "");
    lv_textarea_set_text(s_fields[FIELD_LOCAL_IP], "");
    lv_textarea_set_text(s_fields[FIELD_PEER_IP], "");
    lv_textarea_set_text(s_fields[FIELD_PORT], "51820");
    lv_textarea_set_text(s_fields[FIELD_KEEPALIVE], "25");
    if (wireguard_manager_get_slot(s_edit_slot, &profile) != ESP_OK) {
        refresh_public_key();
        return;
    }
    lv_textarea_set_text(s_fields[FIELD_ENDPOINT], profile.endpoint);
    snprintf(port, sizeof(port), "%u", (unsigned)profile.port);
    lv_textarea_set_text(s_fields[FIELD_PORT], port);
    lv_textarea_set_text(s_fields[FIELD_PEER_KEY], profile.peer_public_key);
    lv_textarea_set_text(s_fields[FIELD_PSK], profile.preshared_key);
    lv_textarea_set_text(s_fields[FIELD_PRIVATE_KEY], profile.private_key);
    lv_textarea_set_text(s_fields[FIELD_LOCAL_IP], profile.local_ip);
    lv_textarea_set_text(s_fields[FIELD_PEER_IP], profile.peer_ip);
    snprintf(keep, sizeof(keep), "%u", (unsigned)profile.keepalive_sec);
    lv_textarea_set_text(s_fields[FIELD_KEEPALIVE], keep);
    memset(&profile, 0, sizeof(profile));
    refresh_public_key();
}

static void on_slot(lv_event_t *event)
{
    int slot = (int)(uintptr_t)lv_event_get_user_data(event);

    if (slot < 0 || slot >= WG_SLOT_COUNT || slot == s_edit_slot) {
        return;
    }
    s_edit_slot = slot;
    s_hint_hold_until = 0;
    load_saved_profile();
    refresh_status();
}

void ui_wireguard_create(lv_obj_t *parent)
{
    lv_obj_t *nav;
    lv_obj_t *body;
    lv_obj_t *header;
    lv_obj_t *title;
    lv_obj_t *close_btn;
    lv_obj_t *priv_row;
    lv_obj_t *psk_row;
    lv_obj_t *pub_row;
    lv_obj_t *pub_title;
    lv_obj_t *gen_btn;
    lv_obj_t *actions;
    lv_obj_t *file_actions;
    lv_coord_t panel_w;
    lv_coord_t panel_h;
    const char *key_chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=";
    const char *ip_chars = "0123456789./";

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
    lv_obj_set_style_pad_column(s_panel, 12, 0);
    lv_obj_set_flex_flow(s_panel, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(s_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_panel, LV_OBJ_FLAG_CLICKABLE);

    nav = lv_obj_create(s_panel);
    lv_obj_set_width(nav, 108);
    lv_obj_set_height(nav, LV_PCT(100));
    lv_obj_set_style_bg_opa(nav, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(nav, 0, 0);
    lv_obj_set_style_pad_all(nav, 0, 0);
    lv_obj_set_style_pad_row(nav, 8, 0);
    lv_obj_set_flex_flow(nav, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(nav, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(nav, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < WG_SLOT_COUNT; ++i) {
        char name[8];
        snprintf(name, sizeof(name), "wg%d", i);
        s_slot_btns[i] = make_button(nav, name, COLOR_MUTED, NULL);
        lv_obj_set_width(s_slot_btns[i], 96);
        lv_obj_set_height(s_slot_btns[i], 44);
        lv_obj_add_event_cb(s_slot_btns[i], on_slot, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
    }

    body = lv_obj_create(s_panel);
    lv_obj_set_height(body, LV_PCT(100));
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_pad_all(body, 0, 0);
    lv_obj_set_style_pad_row(body, 10, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(body, LV_OBJ_FLAG_CLICKABLE);

    header = lv_obj_create(body);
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

    s_hint = lv_label_create(body);
    lv_obj_set_width(s_hint, LV_PCT(100));
    lv_label_set_long_mode(s_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_hint, &APP_FONT, 0);
    lv_obj_set_style_text_color(s_hint, COLOR_TEXT_SUB, 0);

    s_scroll = lv_obj_create(body);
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

    s_fields[FIELD_PSK] = make_field(s_scroll, "预共享密钥", key_chars, 44, true);
    lv_textarea_set_placeholder_text(s_fields[FIELD_PSK], TRS("可留空"));
    psk_row = lv_obj_get_parent(s_fields[FIELD_PSK]);
    gen_btn = make_button(psk_row, "生成", COLOR_PRIMARY, on_generate_psk);
    lv_obj_set_width(gen_btn, 96);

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

    s_fields[FIELD_LOCAL_IP] = make_field(s_scroll, "本机 IP", ip_chars, 18, true);
    s_fields[FIELD_PEER_IP] = make_field(s_scroll, "对端 IP", ip_chars, 18, true);
    lv_textarea_set_placeholder_text(s_fields[FIELD_LOCAL_IP], "10.0.0.1/24");
    lv_textarea_set_placeholder_text(s_fields[FIELD_PEER_IP], "10.0.0.2");
    s_fields[FIELD_KEEPALIVE] = make_field(s_scroll, "心跳(秒)", "0123456789", 5, true);

    actions = lv_obj_create(body);
    lv_obj_set_width(actions, LV_PCT(100));
    lv_obj_set_height(actions, 52);
    lv_obj_set_style_bg_opa(actions, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(actions, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(actions, 0, 0);
    lv_obj_set_style_pad_column(actions, 12, 0);
    lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(actions, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(actions, LV_OBJ_FLAG_SCROLLABLE);

    file_actions = lv_obj_create(actions);
    lv_obj_set_height(file_actions, 52);
    lv_obj_set_flex_grow(file_actions, 1);
    lv_obj_set_style_bg_opa(file_actions, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(file_actions, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(file_actions, 0, 0);
    lv_obj_set_style_pad_column(file_actions, 12, 0);
    lv_obj_set_flex_flow(file_actions, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(file_actions, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(file_actions, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_width(make_button(file_actions, "导入", COLOR_MUTED, on_import), 110);
    lv_obj_set_width(make_button(file_actions, "导出", COLOR_MUTED, on_export), 110);
    lv_obj_set_width(make_button(actions, "保存", COLOR_MUTED, on_save_only), 120);
    s_link_btn = make_button(actions, "连接", COLOR_PRIMARY, on_link);
    lv_obj_set_width(s_link_btn, 140);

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
