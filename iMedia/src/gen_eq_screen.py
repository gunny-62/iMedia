"""Generates eq_ui_gen.h:
  1. FRAG_EQ_PAGE_PANEL: full native Equalizer view injected inside SCRN_App_Settings (shown when PhoneEqPage._widgetHeaderText == 1),
     with pinned header + Active Profile + 10-band visualizer grid/graph at the top, and a native ScrollViewer underneath
     starting with Reverb at the very top (index 0) followed by all 13 clickable preset rows.
  2. FRAG_SET_EQ_VAL: right-side '<Preset>  >' value label for the Equalizer row on the first Settings page.
  3. FRAG_OP_OPEN_EQ: safe ScriptEventOp('CELLPHONE', 'IMEDIA_OPEN_EQ') so clicking Equalizer never triggers Ringtone's broken 0x9493EF99 state.
  4. FRAG_BIND_MAIN_VIS / FRAG_BEH_MAIN_SETFOCUS / FRAG_BIND_MAIN_SETFOCUS: visibility & focus-restoration fragments for GRD_Main_Content.

Run:  python src/gen_eq_screen.py
"""
import collections
import os
import struct
import sys
import types

SDK_LAYOUT = os.path.abspath(os.path.join(os.path.dirname(__file__), "../third_party/rbf_sdk/layout"))
sys.path.insert(0, SDK_LAYOUT)
_pk = types.ModuleType("phonekit")
_pk.__path__ = [os.path.join(SDK_LAYOUT, "phonekit")]
sys.modules["phonekit"] = _pk

from phonekit import ui
from phonekit.game import find, joaat, kid, kids, set_bool, set_text, text
from phonekit.rbftree import AB, AI, S, STR, serialize

# ---- shared tables (audio_fx.cpp reads these) ---------------------------------------------------------------
BANDS_HZ = [31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000]
BAND_LBL = ["31", "62", "125", "250", "500", "1K", "2K", "4K", "8K", "16K"]
PRESETS = [
    ("Flat",         [0.0,  0.0,  0.0,  0.0,  0.0,  0.0,  0.0,  0.0,  0.0,  0.0]),
    ("Bass Boost",   [4.5,  4.0,  3.0,  1.5,  0.0,  0.0,  0.0,  0.0,  0.0,  0.0]),
    ("Bass Reducer", [-5.0, -4.5, -3.5, -2.0, -0.5, 0.0,  0.0,  0.0,  0.0,  0.0]),
    ("Treble Boost", [0.0,  0.0,  0.0,  0.0,  0.0,  0.5,  1.5,  3.0,  4.0,  4.5]),
    ("Vocal Boost",  [-1.5, -1.5, -1.0, 1.0,  2.5,  3.5,  3.0,  1.5,  0.5, -0.5]),
    ("Rock",         [3.5,  3.0,  2.0,  0.5, -1.0, -0.5,  1.0,  2.0,  3.0,  3.5]),
    ("Pop",          [-1.0, -0.5, 0.5,  2.0,  3.0,  3.0,  1.5,  0.5,  1.0,  1.5]),
    ("Hip-Hop",      [4.0,  3.5,  2.0,  1.5, -1.0, -1.0,  0.5,  0.0,  1.5,  2.5]),
    ("Electronic",   [3.5,  3.0,  1.0,  0.0, -1.5,  1.0,  0.5,  1.5,  3.0,  4.0]),
    ("Jazz",         [3.0,  2.0,  1.0,  1.5, -1.0, -1.0,  0.0,  1.0,  2.0,  3.0]),
    ("Classical",    [3.0,  2.5,  1.5,  1.5, -0.5, -0.5,  0.0,  1.5,  2.5,  3.0]),
    ("Acoustic",     [3.0,  3.0,  2.0,  0.5,  1.5,  1.5,  2.5,  3.0,  2.5,  1.5]),
    ("Loudness",     [4.0,  3.0,  1.5,  0.0, -1.0, -0.5, -0.5,  1.5,  3.5,  4.0]),
]
REVERBS = ["Auto (Room)", "Off", "Small Room", "Medium Room", "Large Hall", "Nightclub", "Arena"]

MODEL_EQ = "PhoneEqUI"
MODEL_PG = "PhoneEqPage"

# Binding paths (kept strictly <= 26 bindings per path; game limit is 32!)
P_PRESET     = MODEL_EQ + "._widgetHeaderText"          # int 0..12 (26 bindings: 13 graph sets + 13 active badges)
P_ACTIVE_TXT = MODEL_EQ + "._widgetHeaderRawText"       # string "Flat", "Bass Boost", ... (1 binding)
P_REVERB_TXT = MODEL_EQ + "._widgetSubheaderRawText"    # string "<  Auto (Room)  >" (1 binding)
P_PAGE_OPEN  = MODEL_PG + "._widgetHeaderText"          # int 0 = Main Settings, 1 = Equalizer page (2 bindings)
P_ROW_TXT    = MODEL_PG + "._widgetHeaderRawText"       # string "Flat  >" on Main Settings row (1 binding)
P_FOCUS_PAGE = MODEL_PG + "._widgetSubheaderText"       # int pulsed 63 -> 1 (enter EQ) or 63 -> 0 (back to Main) (2 bindings)

EV_OPEN_EQ      = "IMEDIA_OPEN_EQ"
EV_PRESET       = ["EQ_PRESET_%d" % i for i in range(len(PRESETS))]
EV_PFOC         = ["EQ_PFOC_%d" % i for i in range(len(PRESETS))]
EV_REVERB_NEXT  = "EQ_REVERB_NEXT"
EV_REVERB_FOCUS = "EQ_REVERB_FOCUS"

# ---- graph geometry (compact pinned top card so visualizer stays visible while scrolling presets) -----------
G_H = 192.0            # bar area height
G_DB = 6.0             # +/- 6 dB grid range
G_PX = (G_H / 2.0) / G_DB
COL_W = 50
COL_PAD = 10


def focused_ev(name):
    return ui.ITEM("uiFocusedScriptEventBehavior", ui.V("Name", "focus"), ui.V("EventChannel", "CELLPHONE"),
                   ui.V("HashParameter", ui.event(name)))


def visible_if(path, value):
    return ui.bind_if("Visible", path, value)


def grid_child(**k):
    return ui._typed("DependencyLayoutParams", "rage__GridChildParams", *[AI(n, v) for n, v in k.items()])


def bar_column(p, b, gain):
    """One frequency band column: 0 dB center baseline with boost/cut stem + peak node."""
    clamped = max(-G_DB, min(G_DB, gain))
    h = max(abs(clamped) * G_PX, 3.0)
    center = G_H / 2.0
    top = (center - h) if clamped >= 0 else center
    cap_y = (center - h) if clamped >= 0 else (center + h)
    bar = ui.rect("RECT_EqBar%d_%d" % (p, b), color="COLOR_IMEDIA_ACCENT", radius=6,
                  lp=ui.LP(w=COL_W - 20, h=h, ha="HALIGN_CENTER", va="VALIGN_TOP", m=(0, top, 0, 0)))
    cap = ui.rect("RECT_EqCap%d_%d" % (p, b), color="COLOR_PURE_WHITE", radius=8,
                  lp=ui.LP(w=16, h=16, ha="HALIGN_CENTER", va="VALIGN_TOP", m=(0, max(cap_y - 8, 0), 0, 0)))
    return ui.panel("PAN_EqCol%d_%d" % (p, b), [bar, cap], ui.LP(w=COL_W, h=G_H, ha="HALIGN_LEFT", va="VALIGN_TOP"))


def graph_card():
    kids_ = [ui.rect("RECT_EqGraphBg", color="COLOR_GRAY_XDARK", radius=24, lp=ui.FILL())]
    left = 74
    top = 18
    width = len(BANDS_HZ) * COL_W + (len(BANDS_HZ) - 1) * COL_PAD
    for k, db in enumerate([6, 3, 0, -3, -6]):
        y = top + (G_H / 2.0) - db * G_PX
        kids_.append(ui.rect("RECT_EqGrid%d" % k, color="COLOR_PURE_WHITE", alpha=(48 if db == 0 else 16),
                             lp=ui.LP(w=width, h=(3 if db == 0 else 2), ha="HALIGN_LEFT", va="VALIGN_TOP", m=(left, y - 1, 0, 0))))
        kids_.append(ui.label("TXT_EqDb%d" % k, ("+%d" % db) if db > 0 else str(db), "WIDGET_SUBHEADER_TEXT",
                              ui.LP(w=58, ha="HALIGN_LEFT", va="VALIGN_TOP", m=(10, y - 14, 0, 0)),
                              color="COLOR_TEXT_LIGHT_EMPHASIS_MEDIUM", size=20, halign="RIGHT"))
    for b in range(len(BANDS_HZ)):
        x = left + b * (COL_W + COL_PAD) + COL_W // 2 - 1
        kids_.append(ui.rect("RECT_EqVGrid%d" % b, color="COLOR_PURE_WHITE", alpha=10,
                             lp=ui.LP(w=2, h=G_H, ha="HALIGN_LEFT", va="VALIGN_TOP", m=(x, top, 0, 0))))
    for p, (_, gains) in enumerate(PRESETS):
        cols = [bar_column(p, b, g) for b, g in enumerate(gains)]
        row = ui.stack("STK_EqBars%d" % p, cols, ui.LP(ha="HALIGN_LEFT", va="VALIGN_TOP", m=(left, top, 0, 0)),
                       horizontal=True, padding=COL_PAD)
        pan = ui.panel("PAN_EqSet%d" % p, [row], ui.FILL(), binding=visible_if(P_PRESET, p))
        if p != 0:
            set_bool(pan, "Visible", False)
        kids_.append(pan)
    flbls = [ui.label("TXT_EqHz%d" % b, BAND_LBL[b], "WIDGET_SUBHEADER_TEXT", ui.LP(w=COL_W, ha="HALIGN_LEFT", va="VALIGN_TOP"),
                      color="COLOR_TEXT_LIGHT_EMPHASIS_MEDIUM", size=20, halign="CENTER") for b in range(len(BANDS_HZ))]
    kids_.append(ui.stack("STK_EqHz", flbls, ui.LP(ha="HALIGN_LEFT", va="VALIGN_TOP", m=(left, top + G_H + 6, 0, 0)),
                          horizontal=True, padding=COL_PAD))
    return ui.panel("PAN_EqGraph", kids_, ui.LP(h=top + G_H + 40, m=(24, 2, 24, 4)))


def active_row():
    lbl = ui.label("TXT_EqActiveL", "Active Profile", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_LEFT", va="VALIGN_CENTER", m=(26, 0, 12, 0)), color="COLOR_PURE_BLACK", size=28)
    val = ui.label("TXT_EqActiveR", "Flat", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(12, 0, 26, 0)), color="COLOR_IMEDIA_ACCENT", size=28,
                   binding=ui.bind_text(P_ACTIVE_TXT))
    bg = ui.rect("RECT_EqActiveBg", color="COLOR_PURE_WHITE", radius=18, lp=ui.FILL())
    return ui.panel("ROW_EqActive", [bg, lbl, val], ui.LP(h=64, m=(24, 6, 24, 2)))


def section(name, txt, top_m=6):
    return ui.label(name, txt, "WIDGET_SUBHEADER_TEXT", ui.LP(ha="HALIGN_LEFT", m=(34, top_m, 24, 0)),
                    color="COLOR_GRAY_MID", size=23)


def preset_row(i, name):
    bg = ui.rect("RECT_EqP%d" % i, color="COLOR_PURE_WHITE", radius=18, lp=ui.FILL())
    hi = ui.rect("RECT_EqPHi%d" % i, color="COLOR_PHONE_OS_BLUE", alpha=24, radius=18, lp=ui.FILL(), binding=ui.focus_binding())
    lbl = ui.label("TXT_EqP%d" % i, name, "WIDGET_SUBHEADER_TEXT", ui.LP(ha="HALIGN_LEFT", va="VALIGN_CENTER", m=(26, 0, 12, 0)),
                   color="COLOR_PURE_BLACK", size=30)
    on_dot = ui.rect("RECT_EqPOn%d" % i, color="COLOR_IMEDIA_ACCENT", radius=11,
                     lp=ui.LP(w=22, h=22, ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(0, 0, 28, 0)))
    on_lbl = ui.label("TXT_EqPOn%d" % i, "Active", "WIDGET_SUBHEADER_TEXT",
                      ui.LP(ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(0, 0, 62, 0)), color="COLOR_IMEDIA_ACCENT", size=24)
    on = ui.panel("PAN_EqPOn%d" % i, [on_dot, on_lbl], ui.FILL(), binding=visible_if(P_PRESET, i))
    if i != 0:
        set_bool(on, "Visible", False)
    behs = [ui.focusable(), ui.selectable(ui.event(EV_PRESET[i])), focused_ev(EV_PFOC[i])]
    return ui.panel("ROW_EqP%d" % i, [bg, hi, lbl, on], ui.LP(h=68, m=(24, 2, 24, 2)), behaviors=behs)


def reverb_row():
    bg = ui.rect("RECT_EqRev", color="COLOR_PURE_WHITE", radius=18, lp=ui.FILL())
    hi = ui.rect("RECT_EqRevHi", color="COLOR_PHONE_OS_BLUE", alpha=24, radius=18, lp=ui.FILL(), binding=ui.focus_binding())
    lbl = ui.label("TXT_EqRevL", "Reverb", "WIDGET_SUBHEADER_TEXT", ui.LP(ha="HALIGN_LEFT", va="VALIGN_CENTER", m=(26, 0, 12, 0)),
                   color="COLOR_PURE_BLACK", size=30)
    val = ui.label("TXT_EqRevR", "<  Auto (Room)  >", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(12, 0, 26, 0)), color="COLOR_IMEDIA_ACCENT", size=28,
                   binding=ui.bind_text(P_REVERB_TXT))
    behs = [ui.focusable(), ui.selectable(ui.event(EV_REVERB_NEXT)), focused_ev(EV_REVERB_FOCUS)]
    return ui.panel("ROW_EqReverb", [bg, hi, lbl, val], ui.LP(h=74, m=(24, 2, 24, 2)), behaviors=behs)


def build_eq_page_panel():
    """Full-screen Equalizer panel injected beside GRD_Main_Content inside SCRN_App_Settings.
    Active Profile + 10-Band Visualizer Graph are pinned in fixed row 1 so they NEVER scroll off screen,
    and Reverb is child index 0 at the top of the native ScrollViewer above Presets."""
    top_fixed = ui.stack("SP_EqPinnedTop", [active_row(), graph_card()], ui.LP(), padding=4)
    top_fixed[3].insert(-2, grid_child(row=1))

    # ROW_EqReverb is child index 0 of SP_EqOptions: scrolling back up to Reverb always restores scrollY = 0!
    rows = [
        reverb_row(),
        section("TXT_EqPresetsHdr", "PRESETS", top_m=6),
    ]
    rows += [preset_row(i, name) for i, (name, _) in enumerate(PRESETS)]
    rows += [
        ui.label("TXT_EqHint", "Left / Right on Reverb: Adjust   |   A: Apply Preset   |   B: Back",
                 "WIDGET_SUBHEADER_TEXT", ui.LP(ha="HALIGN_CENTER", m=(24, 8, 24, 26)),
                 color="COLOR_GRAY_MID", size=22, wrap=True),
    ]

    # Exact native RAGE ScrollViewer + StackPanel navigation contract (matches phonekit/app.py:291..295 & 393):
    # - SV_EqOptions: navigable without NavData + ScrollBoundryBegin=1, ScrollBoundryEnd=1, EnableMasking=True, MomentumType/Duration
    # - SP_EqOptions: navigable with RESTORE_FOCUS_ON_NAVIGABLE_NAV + TAKE_NAVIGABLE_FOCUS_ON_FOCUS_HINT
    nav_beh = ui.take_flag(ui.nav("NAV_FLAGS_RESTORE_FOCUS_ON_NAVIGABLE_NAV"))
    sf_beh = ui.ITEM("uiSetFocusOnNavigableBehavior", ui.V("Name", "setFocus"))
    sf_bind = ui.bind_map("BehaviorSet.Behaviors.setFocus.FocusIndex", P_FOCUS_PAGE, {1: 0}, default=63)
    disp_beh = ui.ITEM("rage__fwuiDisplayObjectBehavior", ui.V("SymbolName", "flash.display.Sprite"))

    sp = ui.stack("SP_EqOptions", rows, ui.LP(), padding=8, behaviors=[disp_beh, nav_beh, sf_beh], binding=sf_bind)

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
        ui.V("Name", "SV_EqOptions"),
        ui.CHILDREN(sp),
    )

    hdr_bg = ui.rect("RECT_EqHeader", color="COLOR_PURE_WHITE", radius=28, lp=ui.FILL())
    hdr_txt = ui.label("TXT_EqHeader", "Equalizer", "WIDGET_SUBHEADER_TEXT", ui.CENTER(), color="COLOR_PURE_BLACK", size=42)
    hdr_pan = ui.panel("PAN_EqHeader", [hdr_bg, hdr_txt], ui.FILL())

    # Phone canvas ~1316 px below status bar: 116 (Header) + 328 (Pinned Active Profile + Visualizer) + 872 (Scrollable Reverb + 13 Presets)
    grd = ui.ITEM(
        "rage__fwuiGrid",
        ui.FILL(),
        ui._typed("SpecializedLayoutParams", "rage__GridParams",
                  S("rows",
                    S("Item", ui.AD("size", 116.0)),
                    S("Item", ui.AD("size", 328.0)),
                    S("Item", ui.AD("size", 872.0)))),
        ui.V("Name", "GRD_EqContent"),
        ui.CHILDREN(hdr_pan, top_fixed, sv),
    )

    root = ui.panel("PAN_IMedia_EqPage", [grd], ui.FILL(), binding=visible_if(P_PAGE_OPEN, 1))
    set_bool(root, "Visible", False)
    return root


def build_row_value():
    """Right side of the main Settings 'Equalizer' row: '<Preset>  >' bound to P_ROW_TXT."""
    lbl = ui.label("TXT_IMEqVal", "Flat  >", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_RIGHT", va="VALIGN_CENTER"), color="COLOR_PURE_BLACK", size=30,
                   binding=ui.bind_text(P_ROW_TXT))
    root = ui.panel("PAN_IMediaEqVal", [lbl], ui.LP(w=340, h=52, ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(0, 0, 28, 0)))
    return root


def build_open_eq_op():
    return S("ScriptEventOp", ui.V("EventChannel", "CELLPHONE"), ui.V("HashParameter", EV_OPEN_EQ))


def build_main_vis_bind():
    return visible_if(P_PAGE_OPEN, 0)


def build_main_setfocus_beh():
    return ui.ITEM("uiSetFocusOnNavigableBehavior", ui.V("Name", "setFocus"))


def build_main_setfocus_bind():
    # Value 5 is replaced dynamically in rbf_edit_wrap.c with the exact Equalizer row index (rt_idx + 4).
    return ui.bind_map("BehaviorSet.Behaviors.setFocus.FocusIndex", P_FOCUS_PAGE, {0: 5}, default=63)


def check_binding_limits(*trees):
    c = collections.Counter()
    for t in trees:
        for it in find([t], lambda n: n[1] == "BindingSetup"):
            p = [text(x) for x in it[3] if x[0] == "S" and x[1] == "Path"]
            if p and "." in p[0] and not p[0].startswith("^"):
                c[p[0]] += 1
    print("Binding counts per model field:", dict(c))
    for k, cnt in c.items():
        assert cnt <= 30, f"FATAL: {k} has {cnt} bindings (RAGE fwui max is 32!)"


def c_arr(name, data):
    return "static const uint8_t %s[%d] = {%s};\nstatic const uint32_t %s_len = %du;\n" % (
        name, len(data), ",".join(str(b) for b in data), name, len(data))


def main():
    eq_pan = build_eq_page_panel()
    rowv = build_row_value()
    op_open = build_open_eq_op()
    main_vis = build_main_vis_bind()
    main_sf_beh = build_main_setfocus_beh()
    main_sf_bind = build_main_setfocus_bind()

    check_binding_limits(eq_pan, rowv, main_vis, main_sf_bind)

    b_eq_pan = serialize(None, [eq_pan])
    b_rowv = serialize(None, [rowv])
    b_op_open = serialize(None, [op_open])
    b_main_vis = serialize(None, [main_vis])
    b_main_sf_beh = serialize(None, [main_sf_beh])
    b_main_sf_bind = serialize(None, [main_sf_bind])

    out = os.path.join(os.path.dirname(__file__), "eq_ui_gen.h")
    with open(out, "w", encoding="utf-8") as f:
        f.write("// Auto-generated by gen_eq_screen.py: native in-Settings Equalizer view + preset/reverb tables\n")
        f.write("#pragma once\n#include <stdint.h>\n\n")
        f.write("#define EQ_UI_NUM_BANDS %d\n#define EQ_UI_NUM_PRESETS %d\n#define EQ_UI_NUM_REVERBS %d\n" % (
            len(BANDS_HZ), len(PRESETS), len(REVERBS)))
        f.write("#define EQ_UI_MODEL_HASH 0x%08Xu /* joaat_cs(\"%s\") */\n" % (joaat(MODEL_EQ), MODEL_EQ))
        f.write("#define EQ_PAGE_MODEL_HASH 0x%08Xu /* joaat_cs(\"%s\") */\n" % (joaat(MODEL_PG), MODEL_PG))
        f.write("static const float EQ_UI_BANDS_HZ[EQ_UI_NUM_BANDS] = {%s};\n" % ", ".join("%.1ff" % b for b in BANDS_HZ))
        f.write("static const float EQ_UI_PRESET_GAINS[EQ_UI_NUM_PRESETS][EQ_UI_NUM_BANDS] = {\n")
        for name, g in PRESETS:
            f.write("    {%s}, // %s\n" % (", ".join("%.1ff" % x for x in g), name))
        f.write("};\n")
        f.write("static const char* const EQ_UI_PRESET_NAMES[EQ_UI_NUM_PRESETS] = {%s};\n" % ", ".join('"%s"' % n for n, _ in PRESETS))
        f.write("static const char* const EQ_UI_REVERB_NAMES[EQ_UI_NUM_REVERBS] = {%s};\n" % ", ".join('"%s"' % n for n in REVERBS))
        f.write("static const uint32_t EQ_UI_EV_PRESET[EQ_UI_NUM_PRESETS] = {%s};\n" % ", ".join("0x%08Xu" % joaat(e.lower()) for e in EV_PRESET))
        f.write("static const uint32_t EQ_UI_EV_PFOC[EQ_UI_NUM_PRESETS] = {%s};\n" % ", ".join("0x%08Xu" % joaat(e.lower()) for e in EV_PFOC))
        f.write("#define HASH_IMEDIA_OPEN_EQ 0x%08Xu\n" % joaat(EV_OPEN_EQ.lower()))
        f.write("#define EQ_UI_EV_REVERB_NEXT 0x%08Xu\n#define EQ_UI_EV_REVERB_FOCUS 0x%08Xu\n" % (
            joaat(EV_REVERB_NEXT.lower()), joaat(EV_REVERB_FOCUS.lower())))
        f.write("#define HASH_IMEDIA_EQ_FOCUS 0x%08Xu\n" % joaat("imedia_eq_focus"))
        f.write("#define HASH_IMEDIA_ROW_FOCUS 0x%08Xu\n" % joaat("imedia_row_focus"))
        f.write("#ifndef EQ_UI_NO_BLOBS\n")
        f.write(c_arr("FRAG_EQ_PAGE_PANEL", b_eq_pan))
        f.write(c_arr("FRAG_SET_EQ_VAL", b_rowv))
        f.write(c_arr("FRAG_OP_OPEN_EQ", b_op_open))
        f.write(c_arr("FRAG_BIND_MAIN_VIS", b_main_vis))
        f.write(c_arr("FRAG_BEH_MAIN_SETFOCUS", b_main_sf_beh))
        f.write(c_arr("FRAG_BIND_MAIN_SETFOCUS", b_main_sf_bind))
        f.write("#endif\n")
    print("Generated %s (eq_pan=%d, rowv=%d, op=%d)" % (out, len(b_eq_pan), len(b_rowv), len(b_op_open)))


if __name__ == "__main__":
    main()
