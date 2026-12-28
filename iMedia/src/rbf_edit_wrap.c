#include "rbf_edit_wrap.h"
#include "edit.c"
#include "files.h"
#include "settings_ui_gen.h"
#include "eq_ui_gen.h"
#include "wp_ui_gen.h"
#include "ringtone_ui_gen.h"

#include <stdlib.h>

int fb_file_count(void) {
    return (int)NFILES;
}

const char* fb_file_name(int idx) {
    if (idx < 0 || idx >= (int)NFILES) return "";
    return FILES[idx].name;
}

const char* fb_file_needle(int idx) {
    if (idx < 0 || idx >= (int)NFILES) return "";
    return FILES[idx].needle;
}

int fb_edit_prog(const uint8_t* prog, uint32_t proglen, const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap) {
    if (!prog || proglen == 0) return -1;
    const size_t wsize = 2 * 1024 * 1024;
    void* work = malloc(wsize);
    if (!work) return -1;
    int r = edit_run(prog, proglen, orig, olen, out, cap, work, wsize);
    if (r < 0 && err && err_cap > 0) {
        const char* w = edit_why();
        strncpy(err, w ? w : "unknown", err_cap - 1);
        err[err_cap - 1] = '\0';
    }
    free(work);
    return r;
}

int fb_edit_file(int idx, const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap) {
    if (idx < 0 || idx >= (int)NFILES) return -1;
    return fb_edit_prog(FILES[idx].prog, FILES[idx].proglen, orig, olen, out, cap, err, err_cap);
}

static int s_ci_contains(const uint8_t* hay, uint32_t hlen, const char* needle) {
    size_t nl = strlen(needle);
    if (!hay || nl == 0 || hlen < nl) return 0;
    for (uint32_t i = 0; i + nl <= hlen; ++i) {
        size_t j = 0;
        for (; j < nl; ++j) {
            char a = (char)hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
        }
        if (j == nl) return 1;
    }
    return 0;
}

static int s_tree_has_substr(const en* n, const char* needle, int depth) {
    if (!n || depth > 120) return 0;
    if (n->kind == 'B' && s_ci_contains(n->raw, n->rawlen, needle)) return 1;
    if (n->kind == 'A' && n->atype == 0x60 && n->rawlen > 2 && s_ci_contains(n->raw + 2, n->rawlen - 2, needle)) return 1;
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (s_tree_has_substr(n->kid[i], needle, depth + 1)) return 1;
    }
    return 0;
}

static en* s_parse_frag(const uint8_t* frag, uint32_t flen) {
    en* tmp = e_node('S');
    int top = -1;
    if (!tmp || e_parse(frag, flen, tmp, &top) != 0 || tmp->nk < 1) return 0;
    return tmp->kid[0];
}

static void s_set_str_node(en* n, const char* txt) {
    if (!n) return;
    size_t tl = strlen(txt) + 1;
    uint8_t* buf = (uint8_t*)e_alloc(tl);
    if (!buf) return;
    memcpy(buf, txt, tl);
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'B') {
            n->kid[i]->raw = buf;
            n->kid[i]->rawlen = (uint32_t)tl;
            return;
        }
    }
    en* b = e_node('B');
    if (b) { b->raw = buf; b->rawlen = (uint32_t)tl; e_push(n, b); }
}

static int s_replace_first_text(en* n, const char* label, int depth) {
    if (!n || depth > 80) return 0;
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* c = n->kid[i];
        if (c->kind == 'S' && (e_is(c, 'S', "Text", 4) || e_is(c, 'S', "RawText", 7))) {
            c->name = "RawText";
            c->nlen = 7;
            s_set_str_node(c, label);
            // Drop any BindingSet sibling on this UIText so game doesn't overwrite our label
            uint32_t w = 0;
            for (uint32_t j = 0; j < n->nk; ++j) {
                if (!e_is(n->kid[j], 'S', "BindingSet", 10)) n->kid[w++] = n->kid[j];
            }
            n->nk = w;
            return 1;
        }
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S' && s_replace_first_text(n->kid[i], label, depth + 1)) return 1;
    }
    return 0;
}

static int s_replace_selectable_op(en* n, en* new_op, int depth) {
    if (!n || !new_op || depth > 80) return 0;
    int replaced = 0;
    uint32_t w = 0;
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* c = n->kid[i];
        if (c->kind == 'S' && (e_is(c, 'S', "FlowOp", 6) || e_is(c, 'S', "ScriptEventOp", 13))) {
            if (!replaced) {
                n->kid[w++] = new_op;
                replaced = 1;
            }
            continue; // drop any duplicate FlowOp / ScriptEventOp siblings
        }
        n->kid[w++] = c;
    }
    n->nk = w;
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S' && n->kid[i] != new_op) {
            if (s_replace_selectable_op(n->kid[i], new_op, depth + 1)) replaced = 1;
        }
    }
    return replaced;
}

static int s_is_direct_type_substr(const en* n, const char* needle) {
    if (!n || n->kind != 'S') return 0;
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* a = n->kid[i];
        if (e_is(a, 'A', "type", 4) && a->atype == 0x60 && a->rawlen > 2 &&
            s_ci_contains(a->raw + 2, a->rawlen - 2, needle)) {
            return 1;
        }
    }
    return 0;
}

static int s_replace_any_op_in_selectable(en* n, en* new_op, int depth) {
    if (!n || !new_op || depth > 40) return 0;
    int replaced = 0;
    uint32_t w = 0;
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* c = n->kid[i];
        int is_op = 0;
        if (c->kind == 'S') {
            if (e_is(c, 'S', "FlowOp", 6) || e_is(c, 'S', "ScriptEventOp", 13) ||
                (c->nlen >= 4 && c->name[c->nlen - 2] == 'O' && c->name[c->nlen - 1] == 'p')) {
                is_op = 1;
            } else if (e_is(c, 'S', "Item", 4) &&
                       (s_is_direct_type_substr(c, "FlowOp") ||
                        s_is_direct_type_substr(c, "ScriptEventOp") ||
                        s_is_direct_type_substr(c, "ScreenOp") ||
                        s_is_direct_type_substr(c, "NavigateOp") ||
                        s_is_direct_type_substr(c, "PushScreen"))) {
                is_op = 1;
            }
        }
        if (is_op) {
            if (!replaced) {
                n->kid[w++] = new_op;
                replaced = 1;
            }
            continue;
        }
        n->kid[w++] = c;
    }
    n->nk = w;
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S' && n->kid[i] != new_op) {
            if (s_replace_any_op_in_selectable(n->kid[i], new_op, depth + 1)) replaced = 1;
        }
    }
    return replaced;
}

static void s_replace_str_exact(en* n, const char* old_s, const char* new_s, int depth);

// Neutralize unfinished stock Settings clickable rows (e.g. Third-Party Plugins / cop_scanner_v3.1.9)
// whose stock FlowOp/ScriptEventOp transitions into a dead UI state with no B back-out!
// Keep skip_wp (Wallpaper) and skip_rt (Ringtone) intact because iMedia rewires both to native sub-pages.
static void s_neutralize_stock_selectables(en* n, en* skip_wp, en* skip_rt, int* out_count, int depth) {
    if (!n || n == skip_wp || n == skip_rt || depth > 80) return;
    if (n->kind == 'S' && e_is(n, 'S', "Item", 4) &&
        (s_is_direct_type_substr(n, "uiScreenSelectableBehavior") ||
         s_is_direct_type_substr(n, "SelectableBehavior") ||
         s_is_direct_type_substr(n, "ButtonBehavior"))) {
        en* noop_op = s_parse_frag(FRAG_OP_CYCLE_THEME, FRAG_OP_CYCLE_THEME_len);
        if (noop_op) {
            s_replace_str_exact(noop_op, "IMEDIA_CYCLE_THEME", "IMEDIA_SETTINGS_NOOP", 0);
            if (s_replace_any_op_in_selectable(n, noop_op, 0) && out_count) {
                ++(*out_count);
            }
        }
        return;
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S') {
            s_neutralize_stock_selectables(n->kid[i], skip_wp, skip_rt, out_count, depth + 1);
        }
    }
}

static void s_find_settings_list(en* n, en** out_parent_elem, en** out_children, int* out_idx, int* out_wp_idx, int depth) {
    if (!n || *out_children || depth > 80) return;
    // Search bottom-up so we find the innermost list container whose direct children are
    // the individual Wallpaper and Ringtone rows (never an outer Grid/Screen wrapper).
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S') {
            s_find_settings_list(n->kid[i], out_parent_elem, out_children, out_idx, out_wp_idx, depth + 1);
            if (*out_children) return;
        }
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* c = n->kid[i];
        if (e_is(c, 'S', "Children", 8) && c->nk >= 2) {
            int wp_i = -1, rt_i = -1;
            for (uint32_t j = 0; j < c->nk; ++j) {
                en* ch = c->kid[j];
                if (!e_is(ch, 'S', "Item", 4)) continue;
                int has_wp = s_tree_has_substr(ch, "wallpaper", 0);
                int has_rt = s_tree_has_substr(ch, "ringtone", 0);
                if (has_wp && !has_rt && wp_i < 0) wp_i = (int)j;
                if (has_rt && !has_wp && rt_i < 0) rt_i = (int)j;
            }
            if (wp_i >= 0 && rt_i >= 0 && wp_i != rt_i) {
                *out_parent_elem = n;
                *out_children = c;
                *out_idx = rt_i;
                if (out_wp_idx) *out_wp_idx = wp_i;
                return;
            }
        }
    }
}

static en* s_find_row_attr(en* item) {
    for (uint32_t i = 0; i < item->nk; ++i) {
        en* c = item->kid[i];
        if (e_is(c, 'S', "DependencyLayoutParams", 22)) {
            for (uint32_t j = 0; j < c->nk; ++j) {
                if (e_is(c->kid[j], 'A', "row", 3) && c->kid[j]->atype == 0x10 && c->kid[j]->rawlen == 8) {
                    return c->kid[j];
                }
            }
        }
    }
    return 0;
}

static void s_set_i64_attr(en* attr, int64_t v) {
    if (!attr) return;
    uint8_t* b = (uint8_t*)e_alloc(8);
    if (!b) return;
    memcpy(b, &v, 8);
    attr->raw = b;
    attr->rawlen = 8;
}

static en* s_make_settings_row(const en* tpl, const char* node_name, const char* label,
                               const uint8_t* op_frag, uint32_t op_len,
                               const uint8_t* right_frag, uint32_t right_len) {
    en* row = e_clone(tpl, 0);
    if (!row || E.fail) return 0;
    for (uint32_t i = 0; i < row->nk; ++i) {
        if (e_is(row->kid[i], 'S', "Name", 4)) {
            s_set_str_node(row->kid[i], node_name);
            break;
        }
    }
    s_replace_first_text(row, label, 0);
    en* op = (op_frag && op_len) ? s_parse_frag(op_frag, op_len) : 0;
    if (op) s_replace_selectable_op(row, op, 0);
    en* right_ui = (right_frag && right_len) ? s_parse_frag(right_frag, right_len) : 0;
    if (right_ui) {
        en* ch = 0;
        for (uint32_t i = 0; i < row->nk; ++i) {
            if (e_is(row->kid[i], 'S', "Children", 8)) { ch = row->kid[i]; break; }
        }
        if (!ch) {
            ch = e_node('S');
            if (ch) { ch->name = "Children"; ch->nlen = 8; e_push(row, ch); }
        }
        if (ch) e_push(ch, right_ui);
    }
    return row;
}

static int s_push_behavior_to_focusable(en* n, en* beh, int depth) {
    if (!n || !beh || depth > 80) return 0;
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* c = n->kid[i];
        if (e_is(c, 'S', "Behaviors", 9) && s_tree_has_substr(c, "uiScreenSelectableBehavior", 0)) {
            e_push(c, beh);
            return 1;
        }
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S' && s_push_behavior_to_focusable(n->kid[i], beh, depth + 1)) return 1;
    }
    return 0;
}

static void s_replace_str_exact(en* n, const char* old_s, const char* new_s, int depth) {
    if (!n || depth > 80) return;
    size_t ol = strlen(old_s);
    if (n->kind == 'B' && n->rawlen >= ol && memcmp(n->raw, old_s, ol) == 0 && (n->rawlen == ol || n->raw[ol] == '\0')) {
        size_t nl = strlen(new_s) + 1;
        uint8_t* b = (uint8_t*)e_alloc(nl);
        if (b) {
            memcpy(b, new_s, nl);
            n->raw = b;
            n->rawlen = (uint32_t)nl;
        }
        return;
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        s_replace_str_exact(n->kid[i], old_s, new_s, depth + 1);
    }
}

static void s_drop_ui_rectangles(en* n, int depth) {
    if (!n || depth > 80) return;
    if (n->kind == 'S' && e_is(n, 'S', "Children", 8)) {
        uint32_t w = 0;
        for (uint32_t i = 0; i < n->nk; ++i) {
            en* it = n->kid[i];
            int is_rect = 0;
            for (uint32_t j = 0; j < it->nk; ++j) {
                en* a = it->kid[j];
                if (e_is(a, 'A', "type", 4) && a->atype == 0x60 && a->rawlen == 13 && memcmp(a->raw + 2, "UIRectangle", 11) == 0) {
                    is_rect = 1;
                    break;
                }
            }
            if (!is_rect) n->kid[w++] = it;
        }
        n->nk = w;
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S') s_drop_ui_rectangles(n->kid[i], depth + 1);
    }
}

static void s_set_target_int(en* n, int64_t val, int depth) {
    if (!n || depth > 80) return;
    if (n->kind == 'S' && e_is(n, 'S', "TargetValue", 11)) {
        for (uint32_t i = 0; i < n->nk; ++i) {
            en* item = n->kid[i];
            if (e_is(item, 'A', "value", 5) && item->atype == 0x10 && item->rawlen == 8) {
                s_set_i64_attr(item, val);
                return;
            }
            for (uint32_t j = 0; j < item->nk; ++j) {
                en* a = item->kid[j];
                if (e_is(a, 'A', "value", 5) && a->atype == 0x10 && a->rawlen == 8) {
                    s_set_i64_attr(a, val);
                    return;
                }
            }
        }
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S') s_set_target_int(n->kid[i], val, depth + 1);
    }
}

static en* s_build_timer_right_ui(void) {
    en* root_pan = s_parse_frag(FRAG_SET_THEME_VAL, FRAG_SET_THEME_VAL_len);
    if (!root_pan) return 0;
    s_replace_str_exact(root_pan, "PAN_IMediaThemeVal", "PAN_IMediaTimerVal", 0);
    en* ch = 0;
    for (uint32_t i = 0; i < root_pan->nk; ++i) {
        if (e_is(root_pan->kid[i], 'S', "Children", 8)) { ch = root_pan->kid[i]; break; }
    }
    if (!ch || ch->nk < 1) return 0;
    en* tpl_sub = e_clone(ch->kid[0], 0);
    if (!tpl_sub) return 0;
    s_drop_ui_rectangles(tpl_sub, 0);
    s_replace_str_exact(tpl_sub, "PhoneNav._widgetSubheaderText", "PhoneAppUI._widgetHeaderText", 0);
    ch->nk = 0;
    for (int sec = 1; sec <= 10; ++sec) {
        en* sub = e_clone(tpl_sub, 0);
        if (!sub) return 0;
        char p_nm[24], s_nm[24], t_nm[24], lbl[16];
        snprintf(p_nm, sizeof(p_nm), "PAN_IMTimer%d", sec);
        snprintf(s_nm, sizeof(s_nm), "STK_IMTimer%d", sec);
        snprintf(t_nm, sizeof(t_nm), "TXT_IMTimerLbl%d", sec);
        snprintf(lbl, sizeof(lbl), "< %ds >", sec);
        s_replace_str_exact(sub, "PAN_IMTheme0", p_nm, 0);
        s_replace_str_exact(sub, "STK_IMTheme0", s_nm, 0);
        s_replace_str_exact(sub, "TXT_IMThemeLbl0", t_nm, 0);
        s_replace_str_exact(sub, "Amber Orange", lbl, 0);
        s_set_target_int(sub, (int64_t)sec, 0);
        e_push(ch, sub);
    }
    return root_pan;
}

static en* s_build_blast_right_ui(void) {
    en* root_pan = s_parse_frag(FRAG_SET_THEME_VAL, FRAG_SET_THEME_VAL_len);
    if (!root_pan) return 0;
    s_replace_str_exact(root_pan, "PAN_IMediaThemeVal", "PAN_IHackBlastVal", 0);
    en* ch = 0;
    for (uint32_t i = 0; i < root_pan->nk; ++i) {
        if (e_is(root_pan->kid[i], 'S', "Children", 8)) { ch = root_pan->kid[i]; break; }
    }
    if (!ch || ch->nk < 1) return 0;
    en* tpl_sub = e_clone(ch->kid[0], 0);
    if (!tpl_sub) return 0;
    s_drop_ui_rectangles(tpl_sub, 0);
    s_replace_str_exact(tpl_sub, "PhoneNav._widgetSubheaderText", "PhoneHack._widgetHeaderText", 0);
    ch->nk = 0;
    static const char* kBlastNames[2] = { "< Heavy >", "< Compact >" };
    for (int idx = 0; idx < 2; ++idx) {
        en* sub = e_clone(tpl_sub, 0);
        if (!sub) return 0;
        char p_nm[24], s_nm[24], t_nm[24];
        snprintf(p_nm, sizeof(p_nm), "PAN_IHBlast%d", idx);
        snprintf(s_nm, sizeof(s_nm), "STK_IHBlast%d", idx);
        snprintf(t_nm, sizeof(t_nm), "TXT_IHBlastLbl%d", idx);
        s_replace_str_exact(sub, "PAN_IMTheme0", p_nm, 0);
        s_replace_str_exact(sub, "STK_IMTheme0", s_nm, 0);
        s_replace_str_exact(sub, "TXT_IMThemeLbl0", t_nm, 0);
        s_replace_str_exact(sub, "Amber Orange", kBlastNames[idx], 0);
        s_set_target_int(sub, (int64_t)idx, 0);
        e_push(ch, sub);
    }
    return root_pan;
}

static en* s_find_named_item(en* n, const char* target_name, int depth);
static en* s_find_kid_s(en* n, const char* name);

static void s_merge_binding_set(en* elem, en* bset) {
    if (!elem || !bset) return;
    en* existing_bs = s_find_kid_s(elem, "BindingSet");
    if (existing_bs) {
        en* dst_lr = s_find_kid_s(existing_bs, "LinkRequests");
        en* src_lr = s_find_kid_s(bset, "LinkRequests");
        if (dst_lr && src_lr) {
            for (uint32_t i = 0; i < src_lr->nk; ++i) e_push(dst_lr, src_lr->kid[i]);
        }
        return;
    }
    for (uint32_t i = 0; i < elem->nk; ++i) {
        if (e_is(elem->kid[i], 'S', "Name", 4) || e_is(elem->kid[i], 'S', "Children", 8)) {
            e_insert(elem, i, bset);
            return;
        }
    }
    e_push(elem, bset);
}

static en* s_find_direct_nav_beh(en* elem, en** out_beh_list) {
    if (!elem) return 0;
    en* bs = s_find_kid_s(elem, "BehaviorSet");
    en* bl = bs ? s_find_kid_s(bs, "Behaviors") : 0;
    if (!bl) return 0;
    for (uint32_t i = 0; i < bl->nk; ++i) {
        en* it = bl->kid[i];
        if (e_is(it, 'S', "Item", 4) && s_tree_has_substr(it, "uiScreenNavigationBehavior", 0)) {
            if (out_beh_list) *out_beh_list = bl;
            return it;
        }
    }
    return 0;
}

static en* s_find_innermost_nav_elem(en* n, int depth) {
    if (!n || depth > 40) return 0;
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S') {
            en* sub = s_find_innermost_nav_elem(n->kid[i], depth + 1);
            if (sub) return sub;
        }
    }
    if (e_is(n, 'S', "Item", 4) && s_find_direct_nav_beh(n, 0)) return n;
    return 0;
}

static void s_set_dict_nth_val(en* n, uint32_t target_entry_idx, int64_t val, int depth) {
    if (!n || depth > 30) return;
    if (n->kind == 'S' && e_is(n, 'S', "Dictionary", 10)) {
        if (target_entry_idx < n->nk) {
            en* it = n->kid[target_entry_idx];
            for (uint32_t j = 0; j < it->nk; ++j) {
                en* a = it->kid[j];
                if (e_is(a, 'A', "value", 5) && a->atype == 0x10 && a->rawlen == 8) {
                    s_set_i64_attr(a, val);
                    return;
                }
            }
        }
        return;
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S') s_set_dict_nth_val(n->kid[i], target_entry_idx, val, depth + 1);
    }
}

static void s_attach_main_setfocus(en* nav_elem, int64_t eq_child_idx, int64_t wp_child_idx, int64_t rt_child_idx) {
    en* bl = 0;
    en* nav_beh = s_find_direct_nav_beh(nav_elem, &bl);
    if (!nav_beh || !bl) return;
    const char* kTake = "NAV_FLAGS_TAKE_NAVIGABLE_FOCUS_ON_FOCUS_HINT";
    en* nd = s_find_kid_s(nav_beh, "NavData");
    if (!nd) {
        nd = e_node('S');
        if (nd) {
            nd->name = "NavData"; nd->nlen = 7;
            en* fl = e_node('S');
            if (fl) {
                fl->name = "Flags"; fl->nlen = 5;
                s_set_str_node(fl, kTake);
                e_push(nd, fl);
            }
            e_push(nav_beh, nd);
        }
    } else {
        en* fl = s_find_kid_s(nd, "Flags");
        if (!fl) {
            fl = e_node('S');
            if (fl) { fl->name = "Flags"; fl->nlen = 5; s_set_str_node(fl, kTake); e_push(nd, fl); }
        } else if (fl->nk > 0 && fl->kid[0]->kind == 'B' && !s_ci_contains(fl->kid[0]->raw, fl->kid[0]->rawlen, kTake)) {
            char combined[256];
            snprintf(combined, sizeof(combined), "%.*s %s", (int)fl->kid[0]->rawlen, (const char*)fl->kid[0]->raw, kTake);
            s_set_str_node(fl, combined);
        }
    }
    en* sf_beh = s_parse_frag(FRAG_BEH_MAIN_SETFOCUS, FRAG_BEH_MAIN_SETFOCUS_len);
    en* sf_bind = s_parse_frag(FRAG_BIND_MAIN_SETFOCUS_TRIPLE, FRAG_BIND_MAIN_SETFOCUS_TRIPLE_len);
    if (sf_beh && sf_bind) {
        s_set_dict_nth_val(sf_bind, 0, eq_child_idx, 0);
        s_set_dict_nth_val(sf_bind, 1, wp_child_idx, 0);
        s_set_dict_nth_val(sf_bind, 2, rt_child_idx, 0);
        e_push(bl, sf_beh);
        s_merge_binding_set(nav_elem, sf_bind);
    }
}

int fb_patch_settings_screen(const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, int* out_wp_patched, char* err, size_t err_cap) {
    if (out_wp_patched) *out_wp_patched = 0;
    const size_t wsize = 8 * 1024 * 1024;
    void* work = malloc(wsize);
    if (!work) return -1;
    E.base = (uint8_t*)work; E.size = wsize; E.used = 0; E.fail = 0; E.why[0] = 0;
    en* root = e_node('S');
    int top = -1;
    if (!root || e_parse(orig, olen, root, &top) != 0) {
        if (err && err_cap) strncpy(err, E.why[0] ? E.why : "parse failed", err_cap - 1);
        free(work);
        return -1;
    }
    en* parent_elem = 0;
    en* children = 0;
    int rt_idx = -1, wp_idx = -1;
    s_find_settings_list(root, &parent_elem, &children, &rt_idx, &wp_idx, 0);
    if (!children || rt_idx < 0 || (uint32_t)rt_idx >= children->nk) {
        if (err && err_cap) strncpy(err, "Ringtone/Wallpaper list not found", err_cap - 1);
        free(work);
        return -1;
    }
    en* tpl = children->kid[rt_idx];
    en* r_widget = s_make_settings_row(tpl, "BTN_IMedia_Widget", "Now Playing Widget",
                                       FRAG_OP_TOGGLE_WIDGET, FRAG_OP_TOGGLE_WIDGET_len,
                                       FRAG_SET_WIDGET_SW, FRAG_SET_WIDGET_SW_len);
    en* r_theme  = s_make_settings_row(tpl, "BTN_IMedia_Theme", "Theme Color",
                                       FRAG_OP_CYCLE_THEME, FRAG_OP_CYCLE_THEME_len,
                                       FRAG_SET_THEME_VAL, FRAG_SET_THEME_VAL_len);
    en* r_timer  = s_make_settings_row(tpl, "BTN_IMedia_Timer", "Detonation Timer",
                                       FRAG_OP_CYCLE_THEME, FRAG_OP_CYCLE_THEME_len,
                                       0, 0);
    en* r_blast  = s_make_settings_row(tpl, "BTN_IHack_Blast", "Cellphone Blast",
                                       FRAG_OP_CYCLE_THEME, FRAG_OP_CYCLE_THEME_len,
                                       0, 0);
    en* r_virus  = s_make_settings_row(tpl, "BTN_IHack_Virus", "iHack Virus Mode",
                                       FRAG_OP_TOGGLE_LAND, FRAG_OP_TOGGLE_LAND_len,
                                       FRAG_SET_LAND_SW, FRAG_SET_LAND_SW_len);
    if (!r_widget || !r_theme || !r_timer || !r_blast || !r_virus || E.fail) {
        if (err && err_cap) strncpy(err, E.why[0] ? E.why : "clone failed", err_cap - 1);
        free(work);
        return -1;
    }
    s_replace_str_exact(r_timer, "IMEDIA_CYCLE_THEME", "IMEDIA_CYCLE_TIMER", 0);
    s_replace_str_exact(r_blast, "IMEDIA_CYCLE_THEME", "IMEDIA_CYCLE_BLAST", 0);
    s_replace_str_exact(r_virus, "IMEDIA_TOGGLE_LANDSCAPE", "IMEDIA_TOGGLE_VIRUS", 0);
    s_replace_str_exact(r_virus, "PhoneAppUI._widgetHeaderText", "PhoneIm9._widgetSubheaderText", 0);
    s_replace_str_exact(r_virus, "PAN_IMediaLand", "PAN_IHackVirus", 0);
    s_replace_str_exact(r_virus, "RECT_IMediaLandOff", "RECT_IHackVirusOff", 0);
    s_replace_str_exact(r_virus, "RECT_IMediaLandOn", "RECT_IHackVirusOn", 0);
    s_replace_str_exact(r_virus, "RECT_IMediaLandKnobOff", "RECT_IHackVirusKnobOff", 0);
    s_replace_str_exact(r_virus, "RECT_IMediaLandKnobOn", "RECT_IHackVirusKnobOn", 0);
    // Equalizer row: uses safe ScriptEventOp('CELLPHONE', 'IMEDIA_OPEN_EQ') so pressing A opens the native
    // in-Settings Equalizer view (and NEVER fires Ringtone's broken 0x9493EF99 state that disabled B back-out!).
    en* r_eq = s_make_settings_row(tpl, "BTN_IMedia_Eq", "Equalizer",
                                   FRAG_OP_OPEN_EQ, FRAG_OP_OPEN_EQ_len,
                                   FRAG_SET_EQ_VAL, FRAG_SET_EQ_VAL_len);
    if (!r_eq || E.fail) {
        if (err && err_cap) strncpy(err, E.why[0] ? E.why : "eq clone failed", err_cap - 1);
        free(work);
        return -1;
    }
    {
        en* eq_focus_beh = s_parse_frag(FRAG_BEH_THEME_FOCUS, FRAG_BEH_THEME_FOCUS_len);
        if (eq_focus_beh) {
            s_replace_str_exact(eq_focus_beh, "IMEDIA_THEME_FOCUS", "IMEDIA_EQ_FOCUS", 0);
            s_push_behavior_to_focusable(r_eq, eq_focus_beh, 0);
        }
        // Every other row posts a focus event too, so "the Equalizer row has focus" is always accurate
        // (moving onto Ringtone / Wallpaper must never open the Equalizer screen).
        for (uint32_t i = 0; i < children->nk; ++i) {
            en* row_beh = s_parse_frag(FRAG_BEH_THEME_FOCUS, FRAG_BEH_THEME_FOCUS_len);
            if (!row_beh) break;
            s_replace_str_exact(row_beh, "IMEDIA_THEME_FOCUS", "IMEDIA_ROW_FOCUS", 0);
            s_push_behavior_to_focusable(children->kid[i], row_beh, 0);
        }
        en* w_beh = s_parse_frag(FRAG_BEH_THEME_FOCUS, FRAG_BEH_THEME_FOCUS_len);
        if (w_beh) {
            s_replace_str_exact(w_beh, "IMEDIA_THEME_FOCUS", "IMEDIA_ROW_FOCUS", 0);
            s_push_behavior_to_focusable(r_widget, w_beh, 0);
        }
    }
    {
        en* timer_right = s_build_timer_right_ui();
        if (timer_right) {
            en* rch = 0;
            for (uint32_t i = 0; i < r_timer->nk; ++i) {
                if (e_is(r_timer->kid[i], 'S', "Children", 8)) { rch = r_timer->kid[i]; break; }
            }
            if (!rch) {
                rch = e_node('S');
                if (rch) { rch->name = "Children"; rch->nlen = 8; e_push(r_timer, rch); }
            }
            if (rch) e_push(rch, timer_right);
        }
        en* blast_right = s_build_blast_right_ui();
        if (blast_right) {
            en* rch = 0;
            for (uint32_t i = 0; i < r_blast->nk; ++i) {
                if (e_is(r_blast->kid[i], 'S', "Children", 8)) { rch = r_blast->kid[i]; break; }
            }
            if (!rch) {
                rch = e_node('S');
                if (rch) { rch->name = "Children"; rch->nlen = 8; e_push(r_blast, rch); }
            }
            if (rch) e_push(rch, blast_right);
        }
    }
    /* Hook the Settings Wallpaper row to open our native Custom Wallpaper Page (Custom + Shared Gallery + Stock) */
    en* wp_row = 0;
    if (wp_idx >= 0 && (uint32_t)wp_idx < children->nk) {
        wp_row = children->kid[wp_idx];
        en* wp_op = s_parse_frag(FRAG_OP_OPEN_WP_CLEAN, FRAG_OP_OPEN_WP_CLEAN_len);
        if (wp_op && s_replace_selectable_op(wp_row, wp_op, 0)) {
            if (out_wp_patched) *out_wp_patched = 1;
        }
    }
    /* Reclaim the stock Ringtone row to open our native Ringtone & Text Alert sub-page (mods\ringtone\) */
    en* rt_row = tpl;
    if (rt_row) {
        en* rt_op = s_parse_frag(FRAG_OP_OPEN_RT, FRAG_OP_OPEN_RT_len);
        if (rt_op) {
            s_replace_any_op_in_selectable(rt_row, rt_op, 0);
        }
        en* rt_val = s_parse_frag(FRAG_SET_RT_VAL, FRAG_SET_RT_VAL_len);
        if (rt_val) {
            en* rch = 0;
            for (uint32_t i = 0; i < rt_row->nk; ++i) {
                if (e_is(rt_row->kid[i], 'S', "Children", 8)) { rch = rt_row->kid[i]; break; }
            }
            if (!rch) {
                rch = e_node('S');
                if (rch) { rch->name = "Children"; rch->nlen = 8; e_push(rt_row, rch); }
            }
            if (rch) e_push(rch, rt_val);
        }
    }
    /* Neutralize remaining unfinished stock clickable rows (e.g. Third-Party Plugins -> cop_scanner_v3.1.9)
       BEFORE inserting our own iMedia rows/pages so clicking them can NEVER softlock/freeze the phone! */
    {
        int neutralized = 0;
        s_neutralize_stock_selectables(root, wp_row, rt_row, &neutralized, 0);
    }
    en* theme_focus_beh = s_parse_frag(FRAG_BEH_THEME_FOCUS, FRAG_BEH_THEME_FOCUS_len);
    if (theme_focus_beh) s_push_behavior_to_focusable(r_theme, theme_focus_beh, 0);
    en* timer_focus_beh = s_parse_frag(FRAG_BEH_THEME_FOCUS, FRAG_BEH_THEME_FOCUS_len);
    if (timer_focus_beh) {
        s_replace_str_exact(timer_focus_beh, "IMEDIA_THEME_FOCUS", "IMEDIA_TIMER_FOCUS", 0);
        s_push_behavior_to_focusable(r_timer, timer_focus_beh, 0);
    }
    en* blast_focus_beh = s_parse_frag(FRAG_BEH_THEME_FOCUS, FRAG_BEH_THEME_FOCUS_len);
    if (blast_focus_beh) {
        s_replace_str_exact(blast_focus_beh, "IMEDIA_THEME_FOCUS", "IMEDIA_BLAST_FOCUS", 0);
        s_push_behavior_to_focusable(r_blast, blast_focus_beh, 0);
    }
    en* virus_focus_beh = s_parse_frag(FRAG_BEH_THEME_FOCUS, FRAG_BEH_THEME_FOCUS_len);
    if (virus_focus_beh) {
        s_replace_str_exact(virus_focus_beh, "IMEDIA_THEME_FOCUS", "IMEDIA_VIRUS_FOCUS", 0);
        s_push_behavior_to_focusable(r_virus, virus_focus_beh, 0);
    }

    en* tpl_row_attr = s_find_row_attr(tpl);
    if (tpl_row_attr && parent_elem) {
        int64_t base_r = 0;
        memcpy(&base_r, tpl_row_attr->raw, 8);
        for (uint32_t i = 0; i < children->nk; ++i) {
            en* ra = s_find_row_attr(children->kid[i]);
            if (ra) {
                int64_t rv = 0;
                memcpy(&rv, ra->raw, 8);
                if (rv > base_r) s_set_i64_attr(ra, rv + 6);
            }
        }
        s_set_i64_attr(s_find_row_attr(r_widget), base_r + 1);
        s_set_i64_attr(s_find_row_attr(r_theme), base_r + 2);
        s_set_i64_attr(s_find_row_attr(r_timer), base_r + 3);
        s_set_i64_attr(s_find_row_attr(r_blast), base_r + 4);
        s_set_i64_attr(s_find_row_attr(r_virus), base_r + 5);
        s_set_i64_attr(s_find_row_attr(r_eq), base_r + 6);
        for (uint32_t i = 0; i < parent_elem->nk; ++i) {
            en* slp = parent_elem->kid[i];
            if (e_is(slp, 'S', "SpecializedLayoutParams", 23)) {
                for (uint32_t j = 0; j < slp->nk; ++j) {
                    if (e_is(slp->kid[j], 'S', "rows", 4) && slp->kid[j]->nk > (uint32_t)base_r) {
                        en* rows_el = slp->kid[j];
                        en* r_tpl = rows_el->kid[(uint32_t)base_r];
                        for (int k = 0; k < 6; ++k) {
                            en* rc = e_clone(r_tpl, 0);
                            if (rc) e_insert(rows_el, (uint32_t)base_r + 1 + (uint32_t)k, rc);
                        }
                    }
                }
            }
        }
    }

    e_insert(children, (uint32_t)rt_idx + 1, r_widget);
    e_insert(children, (uint32_t)rt_idx + 2, r_theme);
    e_insert(children, (uint32_t)rt_idx + 3, r_timer);
    e_insert(children, (uint32_t)rt_idx + 4, r_blast);
    e_insert(children, (uint32_t)rt_idx + 5, r_virus);
    e_insert(children, (uint32_t)rt_idx + 6, r_eq);

    // Inject native Equalizer (1), Custom Wallpaper (2), and Ringtone & Text Alert (3) page panels
    // right beside GRD_Main_Content (0) inside SCRN_App_Settings.
    {
        en* scr = (root->nk > 0 && root->kid[0]->kind == 'S') ? root->kid[0] : 0;
        en* scr_ch = scr ? s_find_kid_s(scr, "Children") : 0;
        en* grd_main = s_find_named_item(root, "GRD_Main_Content", 0);
        en* eq_pan = s_parse_frag(FRAG_EQ_PAGE_PANEL, FRAG_EQ_PAGE_PANEL_len);
        en* wp_bg  = s_parse_frag(FRAG_WP_PAGE_BG, FRAG_WP_PAGE_BG_len);
        en* wp_pan = s_parse_frag(FRAG_WP_PAGE_PANEL, FRAG_WP_PAGE_PANEL_len);
        en* rt_pan = s_parse_frag(FRAG_RT_PAGE_PANEL, FRAG_RT_PAGE_PANEL_len);
        en* main_vis = s_parse_frag(FRAG_BIND_MAIN_VIS, FRAG_BIND_MAIN_VIS_len);
        const int64_t eq_child_i = (int64_t)(rt_idx + 6);
        const int64_t wp_child_i = (wp_idx >= 0) ? (int64_t)((wp_idx > rt_idx) ? (wp_idx + 6) : wp_idx) : 0;
        const int64_t rt_child_i = (int64_t)rt_idx;
        if (scr_ch && grd_main && eq_pan && wp_bg && wp_pan && rt_pan && main_vis && !E.fail) {
            s_merge_binding_set(grd_main, main_vis);
            if (parent_elem && s_find_direct_nav_beh(parent_elem, 0)) {
                s_attach_main_setfocus(parent_elem, eq_child_i, wp_child_i, rt_child_i);
            } else {
                en* nav_el = s_find_innermost_nav_elem(grd_main, 0);
                if (nav_el) s_attach_main_setfocus(nav_el, 0, 0, 0);
            }
            e_push(scr_ch, eq_pan);
            e_push(scr_ch, wp_bg);
            e_push(scr_ch, wp_pan);
            e_push(scr_ch, rt_pan);
        }
    }

    W.o = out; W.n = 0; W.cap = cap; W.nn = 0;
    w_put("RBF0", 4);
    if (top >= 0) { uint8_t h[4] = {0xfb, 0xff, (uint8_t)top, (uint8_t)(top >> 8)}; w_put(h, 4); }
    for (uint32_t i = 0; i < root->nk && !E.fail; ++i) w_node(root->kid[i], 0);
    int ret = E.fail ? -1 : (int)W.n;
    if (ret < 0 && err && err_cap) strncpy(err, E.why[0] ? E.why : "serialize failed", err_cap - 1);
    free(work);
    return ret;
}

static en* s_find_named_item(en* n, const char* target_name, int depth) {
    if (!n || depth > 80) return 0;
    if (n->kind == 'S' && e_is(n, 'S', "Item", 4)) {
        for (uint32_t i = 0; i < n->nk; ++i) {
            en* c = n->kid[i];
            if (e_is(c, 'S', "Name", 4) && c->nk > 0 && c->kid[0]->kind == 'B') {
                const uint8_t* b = c->kid[0]->raw;
                uint32_t bl = c->kid[0]->rawlen;
                size_t tl = strlen(target_name);
                if (bl >= tl && memcmp(b, target_name, tl) == 0 && (bl == tl || b[tl] == '\0')) {
                    return n;
                }
            }
        }
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S') {
            en* hit = s_find_named_item(n->kid[i], target_name, depth + 1);
            if (hit) return hit;
        }
    }
    return 0;
}

static en* s_find_kid_s(en* n, const char* name) {
    if (!n) return 0;
    size_t nl = strlen(name);
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* c = n->kid[i];
        if (e_is(c, 'S', name, nl)) return c;
    }
    return 0;
}

static en* s_find_nth_kid_s(en* n, const char* name, uint32_t idx) {
    if (!n) return 0;
    size_t nl = strlen(name);
    uint32_t cur = 0;
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* c = n->kid[i];
        if (e_is(c, 'S', name, nl)) {
            if (cur == idx) return c;
            ++cur;
        }
    }
    return 0;
}

static void s_set_dbl_attr(en* n, const char* attr_name, double val) {
    if (!n) return;
    size_t nl = strlen(attr_name);
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* c = n->kid[i];
        if (e_is(c, 'A', attr_name, nl) && c->atype == 0x40 && c->rawlen == 8) {
            uint8_t* b = (uint8_t*)e_alloc(8);
            if (!b) return;
            memcpy(b, &val, 8);
            c->raw = b;
            return;
        }
    }
}

static int s_get_dbl_attr(en* n, const char* attr_name, double* out) {
    if (!n || !out) return 0;
    size_t nl = strlen(attr_name);
    for (uint32_t i = 0; i < n->nk; ++i) {
        en* c = n->kid[i];
        if (e_is(c, 'A', attr_name, nl) && c->atype == 0x40 && c->rawlen == 8) {
            memcpy(out, c->raw, 8);
            return 1;
        }
    }
    return 0;
}

static int s_serialize_tree(en* root, int top, uint8_t* out, uint32_t cap, char* err, size_t err_cap) {
    W.o = out; W.n = 0; W.cap = cap; W.nn = 0;
    w_put("RBF0", 4);
    if (top >= 0) { uint8_t h[4] = {0xfb, 0xff, (uint8_t)top, (uint8_t)(top >> 8)}; w_put(h, 4); }
    for (uint32_t i = 0; i < root->nk && !E.fail; ++i) w_node(root->kid[i], 0);
    int ret = E.fail ? -1 : (int)W.n;
    if (ret < 0 && err && err_cap) strncpy(err, E.why[0] ? E.why : "serialize failed", err_cap - 1);
    return ret;
}

int fb_compact_homescreen(const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap) {
    const size_t wsize = 2 * 1024 * 1024;
    void* work = malloc(wsize);
    if (!work) return -1;
    E.base = (uint8_t*)work; E.size = wsize; E.used = 0; E.fail = 0; E.why[0] = 0;
    en* root = e_node('S');
    int top = -1;
    if (!root || e_parse(orig, olen, root, &top) != 0) {
        if (err && err_cap) strncpy(err, E.why[0] ? E.why : "parse failed", err_cap - 1);
        free(work);
        return -1;
    }

    // Remove extra topMargin above WPAN_AppList & compact fixed vertical gaps so row 5 (slot 17+)
    // remains visible even while both Reminders and the Now Playing card are on screen.
    en* wpan = s_find_named_item(root, "WPAN_AppList", 0);
    if (wpan) {
        en* lp = s_find_kid_s(wpan, "LayoutParams");
        if (lp) s_set_dbl_attr(lp, "topMargin", 2.0);
        // If WrapPanel has itemHeight/itemWidth/padding, gently tighten vertical spacing if large
        en* slp = s_find_kid_s(wpan, "SpecializedLayoutParams");
        if (slp) {
            double ih = 0.0;
            if (s_get_dbl_attr(slp, "itemHeight", &ih) && ih > 118.0) {
                s_set_dbl_attr(slp, "itemHeight", ih * 0.84);
            }
        }
    }

    en* grid = s_find_named_item(root, "GRD_HomeScreenContent", 0);
    if (grid) {
        en* slp = s_find_kid_s(grid, "SpecializedLayoutParams");
        en* rows = s_find_kid_s(slp, "rows");
        if (rows) {
            const uint32_t r_idx[5] = {1, 5, 7, 8, 9};
            const double   r_px[5]  = {2.0, 2.0, 4.0, 48.0, 8.0};
            for (int k = 0; k < 5; ++k) {
                en* it = s_find_nth_kid_s(rows, "Item", r_idx[k]);
                if (it) s_set_dbl_attr(it, "size", r_px[k]);
            }
        }
    }

    en* card = s_find_named_item(root, "PRE_Custom_Card", 0);
    if (card) {
        en* lp = s_find_kid_s(card, "LayoutParams");
        if (lp) {
            s_set_dbl_attr(lp, "topMargin", 2.0);
            s_set_dbl_attr(lp, "bottomMargin", 0.0);
        }
        en* sc = s_find_named_item(card, "STACK_Content", 0);
        if (sc) {
            en* sclp = s_find_kid_s(sc, "LayoutParams");
            if (sclp) {
                s_set_dbl_attr(sclp, "topMargin", 2.0);
                s_set_dbl_attr(sclp, "bottomMargin", 2.0);
            }
        }
        en* crow = s_find_named_item(card, "STACK_CRow", 0);
        if (crow) {
            en* crlp = s_find_kid_s(crow, "LayoutParams");
            if (crlp) {
                s_set_dbl_attr(crlp, "topMargin", 5.0);
                s_set_dbl_attr(crlp, "bottomMargin", 5.0);
            }
        }
    }

    en* art_nav = s_find_named_item(root, "PAN_CArtNav", 0);
    if (art_nav) {
        en* anlp = s_find_kid_s(art_nav, "LayoutParams");
        if (anlp) {
            s_set_dbl_attr(anlp, "leftMargin", 39.0);
            s_set_dbl_attr(anlp, "topMargin", 2.0);
            s_set_dbl_attr(anlp, "bottomMargin", 0.0);
            s_set_dbl_attr(anlp, "width", 114.0);
            s_set_dbl_attr(anlp, "height", 118.0);
        }
        en* btn_art = s_find_named_item(art_nav, "BTN_CArt", 0);
        if (btn_art) {
            en* balp = s_find_kid_s(btn_art, "LayoutParams");
            if (balp) {
                s_set_dbl_attr(balp, "width", 114.0);
                s_set_dbl_attr(balp, "height", 118.0);
            }
            en* rect_hi = s_find_named_item(btn_art, "RECT_CArtHi", 0);
            if (rect_hi) {
                en* rp = s_find_kid_s(rect_hi, "RadiusProperties");
                if (rp) {
                    s_set_dbl_attr(rp, "RadiusX", 15.0);
                    s_set_dbl_attr(rp, "RadiusY", 15.0);
                }
            }
        }
    }

    int ret = s_serialize_tree(root, top, out, cap, err, err_cap);
    free(work);
    return ret;
}

static void s_compact_tile_dims(en* n, int depth) {
    if (!n || depth > 24) return;
    if (e_is(n, 'S', "LayoutParams", 12)) {
        double h = 0.0, w = 0.0, tm = 0.0, bm = 0.0;
        if (s_get_dbl_attr(n, "height", &h) && h >= 115.0 && h <= 240.0) {
            s_set_dbl_attr(n, "height", h * 0.83);
        }
        if (s_get_dbl_attr(n, "width", &w) && w >= 115.0 && w <= 240.0) {
            s_set_dbl_attr(n, "width", w * 0.90);
        }
        if (s_get_dbl_attr(n, "topMargin", &tm) && tm >= 10.0) {
            s_set_dbl_attr(n, "topMargin", tm * 0.45);
        }
        if (s_get_dbl_attr(n, "bottomMargin", &bm) && bm >= 10.0) {
            s_set_dbl_attr(n, "bottomMargin", bm * 0.45);
        }
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S') s_compact_tile_dims(n->kid[i], depth + 1);
    }
}

int fb_compact_app_tile(const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap) {
    const size_t wsize = 2 * 1024 * 1024;
    void* work = malloc(wsize);
    if (!work) return -1;
    E.base = (uint8_t*)work; E.size = wsize; E.used = 0; E.fail = 0; E.why[0] = 0;
    en* root = e_node('S');
    int top = -1;
    if (!root || e_parse(orig, olen, root, &top) != 0) {
        if (err && err_cap) strncpy(err, E.why[0] ? E.why : "parse failed", err_cap - 1);
        free(work);
        return -1;
    }
    s_compact_tile_dims(root, 0);
    int ret = s_serialize_tree(root, top, out, cap, err, err_cap);
    free(work);
    return ret;
}

static void s_set_operator_str(en* n, const char* op_str, int depth) {
    if (!n || depth > 40) return;
    if (n->kind == 'S' && e_is(n, 'S', "Operator", 8)) {
        s_set_str_node(n, op_str);
        return;
    }
    for (uint32_t i = 0; i < n->nk; ++i) {
        if (n->kid[i]->kind == 'S') s_set_operator_str(n->kid[i], op_str, depth + 1);
    }
}

int fb_vise_homescreen_patch(const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap) {
    const size_t wsize = 2 * 1024 * 1024;
    void* work = malloc(wsize);
    if (!work) return -1;
    E.base = (uint8_t*)work; E.size = wsize; E.used = 0; E.fail = 0; E.why[0] = 0;
    en* root = e_node('S');
    int top = -1;
    if (!root || e_parse(orig, olen, root, &top) != 0) {
        if (err && err_cap) strncpy(err, E.why[0] ? E.why : "parse failed", err_cap - 1);
        free(work);
        return -1;
    }
    // Bind PRE_Hint_Widget (Reminders card) Visible to CINT(3) <= 2047 so it hides automatically
    // on VISE Page 2+ (when CINT(3) has bit 0x1000 set), letting Up on Page 2 row 0 turn back to Page 1!
    en* pause_stk = s_find_named_item(root, "STACK_CPause", 0);
    en* hint_w = s_find_named_item(root, "PRE_Hint_Widget", 0);
    en* src_bs = pause_stk ? s_find_kid_s(pause_stk, "BindingSet") : NULL;
    if (hint_w && src_bs) {
        en* new_bs = e_clone(src_bs, 0);
        if (new_bs) {
            s_set_target_int(new_bs, 2047, 0);
            s_set_operator_str(new_bs, "LESS_EQUAL", 0);
            en* dst_bs = s_find_kid_s(hint_w, "BindingSet");
            if (dst_bs) {
                en* dst_lr = s_find_kid_s(dst_bs, "LinkRequests");
                en* src_lr = s_find_kid_s(new_bs, "LinkRequests");
                if (dst_lr && src_lr && src_lr->nk > 0) {
                    e_push(dst_lr, src_lr->kid[0]);
                }
            } else {
                e_push(hint_w, new_bs);
            }
        }
    }
    int ret = s_serialize_tree(root, top, out, cap, err, err_cap);
    free(work);
    return ret;
}
