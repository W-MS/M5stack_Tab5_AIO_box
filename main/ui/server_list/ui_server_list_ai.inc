static lv_obj_t *s_ai_log;
static lv_obj_t *s_ai_input;
static lv_obj_t *s_ai_keyboard;
static lv_obj_t *s_ai_settings;
static lv_obj_t *s_ai_endpoint;
static lv_obj_t *s_ai_key;
static lv_obj_t *s_ai_model;
static lv_obj_t *s_ai_active_ta;
static lv_timer_t *s_ai_timer;
static int s_ai_shown_count = -1;
static int s_ai_shown_job = -1;
static ui_hw_pinyin_input_t *s_ai_hw_pinyin;
static lv_obj_t *s_ai_pinyin_kb;
static lv_obj_t *s_ai_ime_label;
#if LV_USE_IME_PINYIN != 0
static lv_obj_t *s_ai_pinyin_ime;
static lv_obj_t *s_ai_pinyin_cand;
static ui_pinyin_ime_ext_t *s_ai_pinyin_ext;
#endif

static bool ai_field_uses_ime(lv_obj_t *ta)
{
    return ta && ta != s_ai_key;
}

static bool ai_ime_is_enabled(void)
{
    return ui_hw_pinyin_input_is_enabled(s_ai_hw_pinyin);
}

static void ai_hide_keyboard(void);

static void ai_sync_ime_target(void)
{
    lv_obj_t *ta = ai_field_uses_ime(s_ai_active_ta) ? s_ai_active_ta : NULL;

    ui_hw_pinyin_input_set_target(s_ai_hw_pinyin, ta, ta ? ta : s_ai_input);
}

static void ai_style_tab(lv_obj_t *button, bool selected)
{
    lv_obj_t *label = button ? lv_obj_get_child(button, 0) : NULL;

    if (!button) {
        return;
    }
    lv_obj_set_style_bg_color(button, selected ? THEME_PRIMARY : THEME_BG_HOVER, 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    if (label) {
        lv_obj_set_style_text_color(label, selected ? lv_color_white() : THEME_TEXT_PRIMARY, 0);
    }
}

static void apply_home_tab(int tab)
{
    s_home_tab = tab == 1 ? 1 : 0;
    if (s_list_scroll) {
        if (s_home_tab == 1) {
            lv_obj_add_flag(s_list_scroll, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_list_scroll, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_ai_panel) {
        if (s_home_tab == 1) {
            lv_obj_clear_flag(s_ai_panel, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_ai_panel, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_add_button) {
        if (s_home_tab == 1) {
            lv_obj_add_flag(s_add_button, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_add_button, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_summary_label) {
        if (s_home_tab == 1) {
            lv_obj_add_flag(s_summary_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_summary_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    ai_style_tab(s_tab_ssh, s_home_tab == 0);
    ai_style_tab(s_tab_ai, s_home_tab == 1);
    if (s_home_tab == 1 && s_ai_input && !s_ai_settings) {
        s_ai_active_ta = s_ai_input;
        ai_sync_ime_target();
    } else {
        ai_hide_keyboard();
    }
}

static void on_home_tab(lv_event_t *event)
{
    apply_home_tab((int)(uintptr_t)lv_event_get_user_data(event));
}

static void ai_restore_panel_layout(void)
{
    if (s_root && s_ai_panel) {
        layout_main_screen();
    }
}

static void ai_fit_panel_above_keyboard(lv_obj_t *kb, bool show_cand)
{
    lv_coord_t screen_h;
    lv_coord_t top;
    lv_coord_t kb_h;
    lv_coord_t cand_h;
    lv_coord_t panel_h;

    if (!s_ai_panel || !kb) {
        return;
    }
    layout_main_screen();
    lv_obj_update_layout(kb);
    screen_h = lv_display_get_vertical_resolution(NULL);
    kb_h = lv_obj_get_height(kb);
    if (kb_h < 220) {
        kb_h = 260;
    }
    cand_h = show_cand ? 52 : 0;
    top = lv_obj_get_y(s_ai_panel);
    panel_h = screen_h - top - TOPBAR_HEIGHT - kb_h - cand_h - 8;
    if (panel_h < 180) {
        panel_h = 180;
    }
    lv_obj_set_height(s_ai_panel, panel_h);
}

static void ai_hide_soft_keyboard(void)
{
    if (s_ai_keyboard) {
        lv_keyboard_set_textarea(s_ai_keyboard, NULL);
        lv_obj_add_flag(s_ai_keyboard, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_ai_pinyin_kb) {
        lv_keyboard_set_textarea(s_ai_pinyin_kb, NULL);
        lv_obj_add_flag(s_ai_pinyin_kb, LV_OBJ_FLAG_HIDDEN);
    }
#if LV_USE_IME_PINYIN != 0
    ui_pinyin_ime_ext_reset(s_ai_pinyin_ext);
    if (s_ai_pinyin_cand) {
        lv_obj_add_flag(s_ai_pinyin_cand, LV_OBJ_FLAG_HIDDEN);
    }
#endif
    ai_restore_panel_layout();
}

static void ai_hide_keyboard(void)
{
    ai_hide_soft_keyboard();
    ui_hw_pinyin_input_reset(s_ai_hw_pinyin);
}

static void ai_show_soft_keyboard(lv_obj_t *ta)
{
    bool ime = ai_field_uses_ime(ta) && ai_ime_is_enabled() && s_ai_pinyin_kb;
    lv_obj_t *kb = ime ? s_ai_pinyin_kb : s_ai_keyboard;
    lv_obj_t *other = ime ? s_ai_keyboard : s_ai_pinyin_kb;
    lv_coord_t screen_w;

    if (!ta) {
        ai_hide_soft_keyboard();
        return;
    }
    if (tab5_keyboard_is_present()) {
        ai_hide_soft_keyboard();
        ui_hw_pinyin_input_reposition(s_ai_hw_pinyin);
        return;
    }
    if (other) {
        lv_keyboard_set_textarea(other, NULL);
        lv_obj_add_flag(other, LV_OBJ_FLAG_HIDDEN);
    }
    if (!kb) {
        return;
    }
    screen_w = lv_display_get_horizontal_resolution(NULL);
    lv_keyboard_set_textarea(kb, ta);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_obj_set_width(kb, screen_w > 0 ? screen_w : LV_PCT(100));
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_clear_flag(kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(kb);
#if LV_USE_IME_PINYIN != 0
    ui_pinyin_ime_ext_set_enabled(s_ai_pinyin_ext, ime);
    if (s_ai_pinyin_cand) {
        if (ime) {
            lv_obj_set_size(s_ai_pinyin_cand, screen_w > 0 ? screen_w : LV_PCT(100), 52);
            lv_obj_align_to(s_ai_pinyin_cand, kb, LV_ALIGN_OUT_TOP_MID, 0, 0);
            lv_obj_clear_flag(s_ai_pinyin_cand, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(s_ai_pinyin_cand);
        } else {
            lv_obj_add_flag(s_ai_pinyin_cand, LV_OBJ_FLAG_HIDDEN);
        }
    }
#endif
    ai_fit_panel_above_keyboard(kb, ime);
    raise_status_bar();
    lv_obj_scroll_to_view_recursive(ta, LV_ANIM_OFF);
}

static void ai_set_ime_enabled(bool enabled)
{
    ui_hw_pinyin_input_set_enabled(s_ai_hw_pinyin, enabled);
    if (s_ai_ime_label) {
        lv_label_set_text(s_ai_ime_label, enabled ? "中" : "EN");
    }
    if (s_ai_active_ta && s_ai_keyboard && !lv_obj_has_flag(s_ai_keyboard, LV_OBJ_FLAG_HIDDEN)) {
        ai_show_soft_keyboard(s_ai_active_ta);
    } else if (s_ai_active_ta && s_ai_pinyin_kb && !lv_obj_has_flag(s_ai_pinyin_kb, LV_OBJ_FLAG_HIDDEN)) {
        ai_show_soft_keyboard(s_ai_active_ta);
    }
}

static void on_ai_ime_toggle(lv_event_t *event)
{
    (void)event;
    ai_set_ime_enabled(!ai_ime_is_enabled());
}

static void ai_rebuild_messages(void)
{
    int count;
    int job;

    if (!s_ai_log) {
        return;
    }
    lv_obj_clean(s_ai_log);
    count = ai_chat_history_count();
    job = ai_chat_job_state();
    for (int i = 0; i < count; ++i) {
        char role[16];
        char text[AI_TEXT_MAX];
        lv_obj_t *line;
        bool mine;

        if (!ai_chat_history_get(i, role, sizeof(role), text, sizeof(text))) {
            continue;
        }
        mine = strcmp(role, "user") == 0;
        line = lv_label_create(s_ai_log);
        lv_label_set_text_fmt(line, "%s\n%s", mine ? "我" : "AI", text);
        lv_obj_set_width(line, LV_PCT(100));
        lv_label_set_long_mode(line, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(line, &APP_FONT, 0);
        lv_obj_set_style_text_color(line, mine ? THEME_TEXT_PRIMARY : THEME_SUCCESS_LIGHT, 0);
        lv_obj_set_style_bg_opa(line, LV_OPA_TRANSP, 0);
        mbedtls_platform_zeroize(text, sizeof(text));
    }
    if (job == AI_JOB_BUSY) {
        lv_obj_t *line = lv_label_create(s_ai_log);
        lv_label_set_text(line, TRS("正在回复"));
        lv_obj_set_style_text_font(line, &APP_FONT, 0);
        lv_obj_set_style_text_color(line, THEME_TEXT_SECONDARY, 0);
    }
    s_ai_shown_count = count;
    s_ai_shown_job = job;
    lv_obj_scroll_to_y(s_ai_log, LV_COORD_MAX, LV_ANIM_OFF);
}

static void ai_send_input(void)
{
    const char *text;
    esp_err_t err;

    if (!s_ai_input) {
        return;
    }
    text = lv_textarea_get_text(s_ai_input);
    err = ai_chat_send(text);
    if (err == ESP_OK) {
        lv_textarea_set_text(s_ai_input, "");
        ai_hide_keyboard();
        ai_rebuild_messages();
        return;
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return;
    }
    show_info_dialog("没有发出去", "请先填写内容。");
}

static void on_ai_send(lv_event_t *event)
{
    (void)event;
    ai_send_input();
}

static void on_ai_new(lv_event_t *event)
{
    (void)event;
    ai_chat_clear_history();
    if (s_ai_input) {
        lv_textarea_set_text(s_ai_input, "");
    }
    ai_rebuild_messages();
}

static void on_ai_focus(lv_event_t *event)
{
    lv_obj_t *target = lv_event_get_target(event);

    s_ai_active_ta = target;
    ai_sync_ime_target();
    ai_show_soft_keyboard(target);
}

static void on_ai_keyboard_cancel(lv_event_t *event)
{
    (void)event;
    ai_hide_keyboard();
}

static void on_ai_keyboard_ready(lv_event_t *event)
{
    (void)event;
    if ((s_ai_keyboard && lv_keyboard_get_textarea(s_ai_keyboard) == s_ai_input) ||
        (s_ai_pinyin_kb && lv_keyboard_get_textarea(s_ai_pinyin_kb) == s_ai_input)) {
        ai_send_input();
        return;
    }
    ai_hide_keyboard();
}

static void ai_poll_hardware_keys(void)
{
    if (s_home_tab != 1 || s_form.overlay || !s_ai_active_ta) {
        return;
    }
    if (!tab5_keyboard_is_present() && tab5_keyboard_init() != ESP_OK) {
        return;
    }
    for (int i = 0; i < 8; ++i) {
        tab5_keyboard_event_t evt;
        esp_err_t err = tab5_keyboard_read_event(&evt);
        ui_hw_textarea_key_t key = UI_HW_TEXTAREA_KEY_NONE;

        if (err == ESP_ERR_NOT_FOUND) {
            break;
        }
        if (err != ESP_OK || evt.length == 0) {
            continue;
        }
        {
            bool ime_before = ai_ime_is_enabled();
            if (ui_hw_pinyin_input_handle_event(s_ai_hw_pinyin, evt.chars, evt.length, evt.modifier)) {
                if (ime_before != ai_ime_is_enabled()) {
                    ai_set_ime_enabled(ai_ime_is_enabled());
                }
                continue;
            }
        }
        if (ui_hw_textarea_parse_key(evt.chars, evt.length, &key) &&
            ui_hw_textarea_apply_edit_key(s_ai_active_ta, key)) {
            continue;
        }
        if (ui_hw_textarea_modifier_blocks_text(evt.modifier)) {
            continue;
        }
        for (uint8_t n = 0; n < evt.length; ++n) {
            char ch = evt.chars[n];
            if (ch == '\r' || ch == '\n') {
                if (s_ai_active_ta == s_ai_input) {
                    ai_send_input();
                }
            } else if (ch == '\b' || (uint8_t)ch == 0x7f) {
                lv_textarea_delete_char(s_ai_active_ta);
            } else if ((uint8_t)ch >= 0x20) {
                lv_textarea_add_char(s_ai_active_ta, (uint32_t)(uint8_t)ch);
            }
        }
    }
}

static void ai_timer_cb(lv_timer_t *timer)
{
    int count;
    int job;

    (void)timer;
    if (!s_ai_panel) {
        return;
    }
    count = ai_chat_history_count();
    job = ai_chat_job_state();
    if (count != s_ai_shown_count || job != s_ai_shown_job) {
        ai_rebuild_messages();
    }
    ai_poll_hardware_keys();
}

static lv_obj_t *ai_make_ta(lv_obj_t *parent, const char *placeholder, bool secret)
{
    lv_obj_t *ta = lv_textarea_create(parent);

    lv_obj_set_width(ta, LV_PCT(100));
    lv_obj_set_height(ta, 48);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_placeholder_text(ta, placeholder);
    lv_textarea_set_password_mode(ta, secret);
    lv_obj_set_style_text_font(ta, &APP_FONT, 0);
    lv_obj_add_event_cb(ta, on_ai_focus, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(ta, on_ai_focus, LV_EVENT_CLICKED, NULL);
    return ta;
}

static void close_ai_settings(void)
{
    if (s_ai_settings) {
        lv_obj_del(s_ai_settings);
        s_ai_settings = NULL;
    }
    s_ai_endpoint = NULL;
    s_ai_key = NULL;
    s_ai_model = NULL;
    if (s_ai_active_ta != s_ai_input) {
        s_ai_active_ta = s_ai_input;
    }
    ai_sync_ime_target();
}

static void on_ai_settings_close(lv_event_t *event)
{
    (void)event;
    close_ai_settings();
}

static void on_ai_settings_save(lv_event_t *event)
{
    ai_settings_t settings;
    esp_err_t err;

    (void)event;
    if (!s_ai_endpoint || !s_ai_key || !s_ai_model) {
        return;
    }
    memset(&settings, 0, sizeof(settings));
    strlcpy(settings.endpoint, lv_textarea_get_text(s_ai_endpoint), sizeof(settings.endpoint));
    strlcpy(settings.api_key, lv_textarea_get_text(s_ai_key), sizeof(settings.api_key));
    strlcpy(settings.model, lv_textarea_get_text(s_ai_model), sizeof(settings.model));
    err = ai_chat_save_settings(&settings);
    mbedtls_platform_zeroize(&settings, sizeof(settings));
    if (err != ESP_OK) {
        show_info_dialog("没有保存", "请检查地址、模型和 API Key 的长度。");
        return;
    }
    close_ai_settings();
}

static void show_ai_settings(void)
{
    lv_obj_t *panel;
    lv_obj_t *title;
    lv_obj_t *hint;
    lv_obj_t *row;
    lv_obj_t *save;
    lv_obj_t *close_btn;
    ai_settings_t settings;

    close_ai_settings();
    memset(&settings, 0, sizeof(settings));
    if (ai_chat_get_settings(&settings) != ESP_OK) {
        ai_chat_default_settings(&settings);
    }
    s_ai_settings = create_modal_overlay(NULL);
    panel = create_modal_panel(s_ai_settings, 640, 430);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(panel, 8, 0);
    title = lv_label_create(panel);
    lv_label_set_text(title, TRS("AI 设置"));
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, THEME_TEXT_PRIMARY, 0);
    hint = lv_label_create(panel);
    lv_label_set_text(hint, TRS("模型默认 deepseek-flash，可以修改。"));
    lv_obj_set_width(hint, LV_PCT(100));
    lv_obj_set_style_text_font(hint, &APP_FONT, 0);
    lv_obj_set_style_text_color(hint, THEME_TEXT_SECONDARY, 0);
    s_ai_endpoint = ai_make_ta(panel, "https://api.deepseek.com", false);
    lv_textarea_set_text(s_ai_endpoint, settings.endpoint);
    s_ai_key = ai_make_ta(panel, "API Key", true);
    lv_textarea_set_text(s_ai_key, settings.api_key);
    s_ai_model = ai_make_ta(panel, "deepseek-flash", false);
    lv_textarea_set_text(s_ai_model, settings.model);
    mbedtls_platform_zeroize(&settings, sizeof(settings));
    row = lv_obj_create(panel);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 52);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    save = create_button(row, "保存", &s_style_primary_btn, &s_style_primary_btn_pressed);
    lv_obj_set_height(save, 48);
    lv_obj_set_flex_grow(save, 1);
    lv_obj_add_event_cb(save, on_ai_settings_save, LV_EVENT_CLICKED, NULL);
    close_btn = create_button(row, "关闭", &s_style_secondary_btn, &s_style_secondary_btn_pressed);
    lv_obj_set_height(close_btn, 48);
    lv_obj_set_flex_grow(close_btn, 1);
    lv_obj_add_event_cb(close_btn, on_ai_settings_close, LV_EVENT_CLICKED, NULL);
}

static void ai_panel_create(void)
{
    lv_obj_t *header;
    lv_obj_t *title;
    lv_obj_t *newer;
    lv_obj_t *input_row;
    lv_obj_t *ime_btn;
    lv_obj_t *send;

    if (!s_root || s_ai_panel) {
        return;
    }
    s_ai_panel = lv_obj_create(s_root);
    lv_obj_null_on_delete(&s_ai_panel);
    lv_obj_set_style_bg_color(s_ai_panel, THEME_BG_PRIMARY, 0);
    lv_obj_set_style_bg_opa(s_ai_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_ai_panel, THEME_BORDER_PRIMARY, 0);
    lv_obj_set_style_border_width(s_ai_panel, 1, 0);
    lv_obj_set_style_radius(s_ai_panel, 18, 0);
    lv_obj_set_style_pad_all(s_ai_panel, 16, 0);
    lv_obj_set_style_pad_row(s_ai_panel, 10, 0);
    lv_obj_set_flex_flow(s_ai_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_ai_panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(s_ai_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_ai_panel, LV_OBJ_FLAG_SCROLLABLE);

    header = lv_obj_create(s_ai_panel);
    lv_obj_set_width(header, LV_PCT(100));
    lv_obj_set_height(header, 48);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);
    title = lv_label_create(header);
    lv_label_set_text(title, TRS("AI 对话"));
    lv_obj_set_style_text_font(title, &APP_FONT, 0);
    lv_obj_set_style_text_color(title, THEME_TEXT_PRIMARY, 0);
    newer = create_button(header, "新建", &s_style_secondary_btn, &s_style_secondary_btn_pressed);
    lv_obj_set_size(newer, 110, 44);
    lv_obj_add_event_cb(newer, on_ai_new, LV_EVENT_CLICKED, NULL);

    s_ai_log = lv_obj_create(s_ai_panel);
    lv_obj_set_width(s_ai_log, LV_PCT(100));
    lv_obj_set_flex_grow(s_ai_log, 1);
    lv_obj_set_style_bg_opa(s_ai_log, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(s_ai_log, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_ai_log, 0, 0);
    lv_obj_set_style_pad_row(s_ai_log, 10, 0);
    lv_obj_set_flex_flow(s_ai_log, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_ai_log, LV_DIR_VER);

    input_row = lv_obj_create(s_ai_panel);
    lv_obj_set_width(input_row, LV_PCT(100));
    lv_obj_set_height(input_row, 56);
    lv_obj_set_style_bg_opa(input_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(input_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(input_row, 0, 0);
    lv_obj_set_style_pad_column(input_row, 8, 0);
    lv_obj_set_flex_flow(input_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(input_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(input_row, LV_OBJ_FLAG_SCROLLABLE);
    s_ai_input = ai_make_ta(input_row, "输入消息", false);
    lv_obj_set_flex_grow(s_ai_input, 1);
    lv_textarea_set_max_length(s_ai_input, AI_TEXT_MAX - 1);
    ime_btn = create_button(input_row, "中", &s_style_secondary_btn, &s_style_secondary_btn_pressed);
    lv_obj_set_size(ime_btn, 64, 48);
    s_ai_ime_label = lv_obj_get_child(ime_btn, 0);
    lv_obj_add_event_cb(ime_btn, on_ai_ime_toggle, LV_EVENT_CLICKED, NULL);
    send = create_button(input_row, "发送", &s_style_primary_btn, &s_style_primary_btn_pressed);
    lv_obj_set_size(send, 110, 48);
    lv_obj_add_event_cb(send, on_ai_send, LV_EVENT_CLICKED, NULL);

    s_ai_ime_host = lv_obj_create(s_root);
    lv_obj_null_on_delete(&s_ai_ime_host);
    lv_obj_set_pos(s_ai_ime_host, 0, 0);
    {
        int32_t screen_h = lv_display_get_vertical_resolution(NULL);
        lv_obj_set_size(s_ai_ime_host,
                        LV_PCT(100),
                        screen_h > TOPBAR_HEIGHT ? (screen_h - TOPBAR_HEIGHT) : LV_PCT(100));
    }
    lv_obj_set_style_bg_opa(s_ai_ime_host, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(s_ai_ime_host, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_ai_ime_host, 0, 0);
    lv_obj_set_style_radius(s_ai_ime_host, 0, 0);
    lv_obj_add_flag(s_ai_ime_host, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_remove_flag(s_ai_ime_host, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_ai_keyboard = lv_keyboard_create(s_ai_ime_host);
    lv_obj_add_flag(s_ai_keyboard, LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_width(s_ai_keyboard, LV_PCT(100));
    lv_obj_set_style_text_font(s_ai_keyboard, APP_KEYBOARD_FONT, LV_PART_MAIN);
    lv_obj_set_style_text_font(s_ai_keyboard, APP_KEYBOARD_FONT, LV_PART_ITEMS);
    lv_obj_align(s_ai_keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_event_cb(s_ai_keyboard, on_ai_keyboard_ready, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_ai_keyboard, on_ai_keyboard_cancel, LV_EVENT_CANCEL, NULL);

    s_ai_pinyin_kb = lv_keyboard_create(s_ai_ime_host);
    lv_obj_add_flag(s_ai_pinyin_kb, LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_width(s_ai_pinyin_kb, LV_PCT(100));
    lv_obj_set_style_text_font(s_ai_pinyin_kb, APP_KEYBOARD_FONT, LV_PART_MAIN);
    lv_obj_set_style_text_font(s_ai_pinyin_kb, APP_KEYBOARD_FONT, LV_PART_ITEMS);
    lv_obj_align(s_ai_pinyin_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_event_cb(s_ai_pinyin_kb, on_ai_keyboard_ready, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_ai_pinyin_kb, on_ai_keyboard_cancel, LV_EVENT_CANCEL, NULL);

    {
        ui_hw_pinyin_input_config_t pinyin_cfg = {
            .parent = s_ai_ime_host,
            .target_ta = s_ai_input,
            .anchor = s_ai_input,
            .width = 0,
            .height = 52,
        };
        s_ai_hw_pinyin = ui_hw_pinyin_input_create(&pinyin_cfg);
    }
    ai_set_ime_enabled(app_i18n_default_chinese_input());

#if LV_USE_IME_PINYIN != 0
    s_ai_pinyin_ime = lv_ime_pinyin_create(s_ai_panel);
    lv_obj_set_style_text_font(s_ai_pinyin_ime, APP_KEYBOARD_FONT, 0);
    lv_ime_pinyin_set_keyboard(s_ai_pinyin_ime, s_ai_pinyin_kb);
    lv_ime_pinyin_set_dict(s_ai_pinyin_ime, g_app_pinyin_dict);
    lv_ime_pinyin_set_mode(s_ai_pinyin_ime, LV_IME_PINYIN_MODE_K26);
    s_ai_pinyin_cand = lv_ime_pinyin_get_cand_panel(s_ai_pinyin_ime);
    lv_obj_set_width(s_ai_pinyin_cand, LV_PCT(100));
    lv_obj_set_height(s_ai_pinyin_cand, 52);
    lv_obj_add_flag(s_ai_pinyin_cand, LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_color(s_ai_pinyin_cand, THEME_BG_PANEL, 0);
    lv_obj_set_style_bg_opa(s_ai_pinyin_cand, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ai_pinyin_cand, 1, 0);
    lv_obj_set_style_border_color(s_ai_pinyin_cand, THEME_BORDER_SECONDARY, 0);
    lv_obj_set_style_radius(s_ai_pinyin_cand, 0, 0);
    lv_obj_set_style_pad_all(s_ai_pinyin_cand, 2, 0);
    lv_obj_set_style_text_font(s_ai_pinyin_cand, &APP_IME_CAND_FONT, 0);
    lv_obj_set_style_text_font(s_ai_pinyin_cand, &APP_IME_CAND_FONT, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_ai_pinyin_cand, THEME_TEXT_PRIMARY, LV_PART_ITEMS);
    s_ai_pinyin_ext = ui_pinyin_ime_ext_create(s_ai_pinyin_ime, s_ai_pinyin_kb, s_ai_pinyin_cand);
    ui_pinyin_ime_ext_set_enabled(s_ai_pinyin_ext, ai_ime_is_enabled());
#endif

    if (!s_ai_timer) {
        s_ai_timer = lv_timer_create(ai_timer_cb, 400, NULL);
    }
    ai_rebuild_messages();
}
