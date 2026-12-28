"""Generates ringtone_ui_gen.h:
  1. FRAG_RT_PAGE_PANEL: full native Ringtone & Text Alert page injected inside SCRN_App_Settings_Main
     (shown when PhoneEqPage._widgetHeaderText == 3), with header, Active Sound summary, Sound Type switcher
     (Ringtone / Text Alert), and 8 dynamic clickable/auto-previewable rows from mods\\ringtone\\.
  2. FRAG_SET_RT_VAL: right-side '<Active Ringtone>  >' value label for the Main Settings 'Ringtone' row.
  3. FRAG_OP_OPEN_RT: safe ScriptEventOp('CELLPHONE', 'IMEDIA_OPEN_RINGTONE') reclaiming the broken stock Ringtone row.
  4. FRAG_BIND_MAIN_SETFOCUS_TRIPLE: restores focus onto Equalizer (0), Wallpaper (3), or Ringtone (4) when pressing B.

Run:  python src/gen_ringtone_screen.py
"""
import collections
import os
import sys
import types

SDK_LAYOUT = os.path.abspath(os.path.join(os.path.dirname(__file__), "../third_party/rbf_sdk/layout"))
sys.path.insert(0, SDK_LAYOUT)
_pk = types.ModuleType("phonekit")
_pk.__path__ = [os.path.join(SDK_LAYOUT, "phonekit")]
sys.modules["phonekit"] = _pk

from phonekit import ui
from phonekit.game import find, joaat, set_bool, text
from phonekit.rbftree import AB, AI, S, serialize

NUM_ROWS = 16

MODEL_PG  = "PhoneEqPage"
MODEL_RT0 = "PhoneRt0"
MODEL_RT1 = "PhoneRt1"
MODEL_RT2 = "PhoneRt2"
MODEL_RT3 = "PhoneRt3"
MODEL_RT4 = "PhoneRt4"
MODEL_RT5 = "PhoneRt5"
MODEL_RT6 = "PhoneRt6"
MODEL_RT7 = "PhoneRt7"
MODEL_RT8 = "PhoneRt8"
MODEL_RT9 = "PhoneRt9"

P_PAGE_OPEN    = MODEL_PG + "._widgetHeaderText"       # 0=Main, 1=EQ, 2=WP, 3=Ringtone
P_FOCUS_PAGE   = MODEL_PG + "._widgetSubheaderText"    # 0=EQ row, 1=EQ page, 2=WP page, 3=WP row, 4=RT row, 5=RT page

P_ACTIVE_SLOT  = MODEL_RT0 + "._widgetHeaderText"      # int 0..7 or 99 (8 bindings)
P_VIS_COUNT    = MODEL_RT0 + "._widgetSubheaderText"   # int 1..8 (8 bindings)
P_MODE_TXT     = MODEL_RT0 + "._widgetHeaderRawText"   # "<  Ringtone  >" / "<  Text Alert  >"
P_MAIN_ROW_VAL = MODEL_RT0 + "._widgetSubheaderRawText"# "Default  >" / "MySong  >"

P_ACTIVE_TXT   = MODEL_RT1 + "._widgetHeaderRawText"   # Active sound name
P_FOOTER_TXT   = MODEL_RT1 + "._widgetSubheaderRawText"# Footer hint + page indicator

ROW_TXT_PATHS = [
    MODEL_RT2 + "._widgetHeaderRawText",
    MODEL_RT2 + "._widgetSubheaderRawText",
    MODEL_RT3 + "._widgetHeaderRawText",
    MODEL_RT3 + "._widgetSubheaderRawText",
    MODEL_RT4 + "._widgetHeaderRawText",
    MODEL_RT4 + "._widgetSubheaderRawText",
    MODEL_RT5 + "._widgetHeaderRawText",
    MODEL_RT5 + "._widgetSubheaderRawText",
    MODEL_RT6 + "._widgetHeaderRawText",
    MODEL_RT6 + "._widgetSubheaderRawText",
    MODEL_RT7 + "._widgetHeaderRawText",
    MODEL_RT7 + "._widgetSubheaderRawText",
    MODEL_RT8 + "._widgetHeaderRawText",
    MODEL_RT8 + "._widgetSubheaderRawText",
    MODEL_RT9 + "._widgetHeaderRawText",
    MODEL_RT9 + "._widgetSubheaderRawText",
]

EV_OPEN_RT     = "IMEDIA_OPEN_RINGTONE"
EV_RT_MODE     = "RT_TOGGLE_MODE"
EV_RT_MODE_FOC = "RT_MODE_FOCUS"
EV_RT_SEL      = ["RT_SEL_%d" % i for i in range(NUM_ROWS)]
EV_RT_FOC      = ["RT_FOC_%d" % i for i in range(NUM_ROWS)]


def joaat_lc(s):
    return joaat(s.lower())


def focused_ev(name):
    return ui.ITEM("uiFocusedScriptEventBehavior", ui.V("Name", "focus"), ui.V("EventChannel", "CELLPHONE"),
                   ui.V("HashParameter", ui.event(name)))


def visible_if(path, value):
    return ui.bind_if("Visible", path, value)


def grid_child(**k):
    return ui._typed("DependencyLayoutParams", "rage__GridChildParams", *[AI(n, v) for n, v in k.items()])


def active_card():
    lbl = ui.label("TXT_RtActiveL", "Active Sound", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_LEFT", va="VALIGN_CENTER", m=(26, 0, 12, 0)), color="COLOR_PURE_BLACK", size=28)
    val = ui.label("TXT_RtActiveR", "Stock Default", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(w=420, ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(12, 0, 26, 0)),
                   color="COLOR_IMEDIA_ACCENT", size=28, ellipsis=True, halign="RIGHT",
                   binding=ui.bind_text(P_ACTIVE_TXT))
    bg = ui.rect("RECT_RtActiveBg", color="COLOR_PURE_WHITE", radius=18, lp=ui.FILL())
    return ui.panel("ROW_RtActive", [bg, lbl, val], ui.LP(h=68, m=(24, 10, 24, 4)))


def mode_row():
    bg = ui.rect("RECT_RtMode", color="COLOR_PURE_WHITE", radius=18, lp=ui.FILL())
    hi = ui.rect("RECT_RtModeHi", color="COLOR_PHONE_OS_BLUE", alpha=24, radius=18, lp=ui.FILL(), binding=ui.focus_binding())
    lbl = ui.label("TXT_RtModeL", "Sound Type", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_LEFT", va="VALIGN_CENTER", m=(26, 0, 12, 0)), color="COLOR_PURE_BLACK", size=30)
    val = ui.label("TXT_RtModeR", "<  Ringtone  >", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(12, 0, 26, 0)), color="COLOR_IMEDIA_ACCENT", size=28,
                   binding=ui.bind_text(P_MODE_TXT))
    behs = [ui.focusable(), ui.selectable(ui.event(EV_RT_MODE)), focused_ev(EV_RT_MODE_FOC)]
    return ui.panel("ROW_RtMode", [bg, hi, lbl, val], ui.LP(h=74, m=(24, 2, 24, 2)), behaviors=behs)


def item_row(i):
    bg = ui.rect("RECT_RtI%d" % i, color="COLOR_PURE_WHITE", radius=18, lp=ui.FILL())
    hi = ui.rect("RECT_RtIHi%d" % i, color="COLOR_PHONE_OS_BLUE", alpha=24, radius=18, lp=ui.FILL(), binding=ui.focus_binding())
    lbl = ui.label("TXT_RtI%d" % i, "Stock Default" if i == 0 else " ", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(w=560, ha="HALIGN_LEFT", va="VALIGN_CENTER", m=(26, 0, 12, 0)),
                   color="COLOR_PURE_BLACK", size=29, ellipsis=True, halign="LEFT",
                   binding=ui.bind_text(ROW_TXT_PATHS[i]))
    on_dot = ui.rect("RECT_RtIOn%d" % i, color="COLOR_IMEDIA_ACCENT", radius=11,
                     lp=ui.LP(w=22, h=22, ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(0, 0, 28, 0)))
    on_lbl = ui.label("TXT_RtIOn%d" % i, "Active", "WIDGET_SUBHEADER_TEXT",
                      ui.LP(ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(0, 0, 62, 0)), color="COLOR_IMEDIA_ACCENT", size=24)
    on = ui.panel("PAN_RtIOn%d" % i, [on_dot, on_lbl], ui.FILL(), binding=visible_if(P_ACTIVE_SLOT, i))
    if i != 0:
        set_bool(on, "Visible", False)
    behs = [ui.focusable(), ui.selectable(ui.event(EV_RT_SEL[i])), focused_ev(EV_RT_FOC[i])]
    vis_bind = ui.bind_if("Visible", P_VIS_COUNT, i + 1, op="GREATER_EQUAL")
    pan = ui.panel("ROW_RtI%d" % i, [bg, hi, lbl, on], ui.LP(h=76, m=(24, 2, 24, 2)), behaviors=behs, binding=vis_bind)
    if i != 0:
        set_bool(pan, "Visible", False)
    return pan


def build_rt_page_panel():
    top_fixed = ui.stack("SP_RtPinnedTop", [active_card()], ui.LP(), padding=4)
    top_fixed[3].insert(-2, grid_child(row=1))

    sec = ui.label("TXT_RtListHdr", "RINGTONES  (Native & iMedia\\ringtones\\)", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_LEFT", m=(34, 10, 24, 2)), color="COLOR_GRAY_MID", size=22)
    rows = [mode_row(), sec] + [item_row(i) for i in range(NUM_ROWS)]
    rows.append(
        ui.label("TXT_RtHint", "Highlight: Auto-Preview  |  A: Select  |  B: Back",
                 "WIDGET_SUBHEADER_TEXT", ui.LP(w=796, ha="HALIGN_CENTER", m=(24, 12, 24, 26)),
                 color="COLOR_GRAY_MID", size=22, wrap=True, halign="CENTER",
                 binding=ui.bind_text(P_FOOTER_TXT))
    )

    nav_beh = ui.take_flag(ui.nav("NAV_FLAGS_RESTORE_FOCUS_ON_NAVIGABLE_NAV"))
    sf_beh = ui.ITEM("uiSetFocusOnNavigableBehavior", ui.V("Name", "setFocus"))
    sf_bind = ui.bind_map("BehaviorSet.Behaviors.setFocus.FocusIndex", P_FOCUS_PAGE, {5: 0}, default=63)
    disp_beh = ui.ITEM("rage__fwuiDisplayObjectBehavior", ui.V("SymbolName", "flash.display.Sprite"))

    sp = ui.stack("SP_RtOptions", rows, ui.LP(), padding=8, behaviors=[disp_beh, nav_beh, sf_beh], binding=sf_bind)

    sv = ui.ITEM(
        "rage__fwuiScrollViewer",
        ui.LP(va="VALIGN_STRETCH", m=(0, 6, 0, 0)),
        S("BehaviorSet", S("Behaviors", ui.nav(None))),
        ui._typed("SpecializedLayoutParams", "rage__ScrollViewerParams", AB("scrollHorizontally", False)),
        AI("ScrollBoundryBegin", 1),
        AI("ScrollBoundryEnd", 1),
        AB("EnableMasking", True),
        ui.V("MomentumType", "EASE_quadratic_EO"),
        ui.V("MomentumDurationId", "LONG_SMOOTH"),
        grid_child(row=2),
        ui.V("Name", "SV_RtOptions"),
        ui.CHILDREN(sp),
    )

    hdr_bg = ui.rect("RECT_RtHeader", color="COLOR_PURE_WHITE", radius=28, lp=ui.FILL())
    hdr_txt = ui.label("TXT_RtHeader", "Ringtone", "WIDGET_SUBHEADER_TEXT", ui.CENTER(), color="COLOR_PURE_BLACK", size=42)
    hdr_pan = ui.panel("PAN_RtHeader", [hdr_bg, hdr_txt], ui.FILL())

    grd = ui.ITEM(
        "rage__fwuiGrid",
        ui.FILL(),
        ui._typed("SpecializedLayoutParams", "rage__GridParams",
                  S("rows",
                    S("Item", ui.AD("size", 116.0)),
                    S("Item", ui.AD("size", 90.0)),
                    S("Item", ui.AD("size", 1110.0)))),
        ui.V("Name", "GRD_RtContent"),
        ui.CHILDREN(hdr_pan, top_fixed, sv),
    )

    root = ui.panel("PAN_IMedia_RingtonePage", [grd], ui.FILL(), binding=visible_if(P_PAGE_OPEN, 3))
    set_bool(root, "Visible", False)
    return root


def build_rt_row_val():
    lbl = ui.label("TXT_IMRtVal", "Default  >", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_RIGHT", va="VALIGN_CENTER"),
                   color="COLOR_PURE_BLACK", size=28, ellipsis=True, halign="RIGHT",
                   binding=ui.bind_text(P_MAIN_ROW_VAL))
    return ui.panel("PAN_IMediaRtVal", [lbl],
                    ui.LP(w=360, h=52, ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(0, 0, 28, 0)))


def build_open_rt_op():
    return S("ScriptEventOp", ui.V("EventChannel", "CELLPHONE"), ui.V("HashParameter", EV_OPEN_RT))


def build_main_setfocus_bind_triple():
    # Entry 0 (key 0) -> eq_child_i, Entry 1 (key 3) -> wp_child_i, Entry 2 (key 4) -> rt_child_i
    return ui.bind_map("BehaviorSet.Behaviors.setFocus.FocusIndex", P_FOCUS_PAGE, {0: 5, 3: 6, 4: 1}, default=63)


def check_binding_limits(*trees):
    c = collections.Counter()
    for t in trees:
        for it in find([t], lambda n: n[1] == "BindingSetup"):
            p = [text(x) for x in it[3] if x[0] == "S" and x[1] == "Path"]
            if p and "." in p[0] and not p[0].startswith("^"):
                c[p[0]] += 1
    print("Ringtone UI binding counts:", dict(c))
    for k, cnt in c.items():
        assert cnt <= 28, f"FATAL: {k} has {cnt} bindings (max 32!)"


def c_arr(name, data):
    return "static const uint8_t %s[%d] = {%s};\nstatic const uint32_t %s_len = %du;\n" % (
        name, len(data), ",".join(str(b) for b in data), name, len(data))


def main():
    rt_pan = build_rt_page_panel()
    rt_rowv = build_rt_row_val()
    rt_op = build_open_rt_op()
    sf_triple = build_main_setfocus_bind_triple()

    check_binding_limits(rt_pan, rt_rowv, sf_triple)

    b_rt_pan = serialize(None, [rt_pan])
    b_rt_rowv = serialize(None, [rt_rowv])
    b_rt_op = serialize(None, [rt_op])
    b_sf_triple = serialize(None, [sf_triple])

    out = os.path.join(os.path.dirname(__file__), "ringtone_ui_gen.h")
    with open(out, "w", encoding="utf-8") as f:
        f.write("// AUTO-GENERATED by src/gen_ringtone_screen.py -- DO NOT EDIT BY HAND\n")
        f.write("#pragma once\n#include <stdint.h>\n\n")
        f.write("#define RT_UI_NUM_ROWS %d\n" % NUM_ROWS)
        for idx, m in enumerate([MODEL_RT0, MODEL_RT1, MODEL_RT2, MODEL_RT3, MODEL_RT4, MODEL_RT5, MODEL_RT6, MODEL_RT7, MODEL_RT8, MODEL_RT9]):
            f.write("#define RT_UI_MODEL_HASH_%d 0x%08Xu\n" % (idx, joaat(m)))
        f.write("#define RT_UI_EV_OPEN     0x%08Xu\n" % joaat_lc(EV_OPEN_RT))
        f.write("#define RT_UI_EV_MODE     0x%08Xu\n" % joaat_lc(EV_RT_MODE))
        f.write("#define RT_UI_EV_MODE_FOC 0x%08Xu\n\n" % joaat_lc(EV_RT_MODE_FOC))
        f.write("static const uint32_t RT_UI_EV_SEL[RT_UI_NUM_ROWS] = {%s};\n" %
                ",".join("0x%08Xu" % joaat_lc(e) for e in EV_RT_SEL))
        f.write("static const uint32_t RT_UI_EV_FOC[RT_UI_NUM_ROWS] = {%s};\n\n" %
                ",".join("0x%08Xu" % joaat_lc(e) for e in EV_RT_FOC))
        f.write(c_arr("FRAG_RT_PAGE_PANEL", b_rt_pan))
        f.write(c_arr("FRAG_SET_RT_VAL", b_rt_rowv))
        f.write(c_arr("FRAG_OP_OPEN_RT", b_rt_op))
        f.write(c_arr("FRAG_BIND_MAIN_SETFOCUS_TRIPLE", b_sf_triple))
    print(f"Wrote {out} (panel={len(b_rt_pan)}B, rowval={len(b_rt_rowv)}B, op={len(b_rt_op)}B, sf={len(b_sf_triple)}B)")


if __name__ == "__main__":
    main()
