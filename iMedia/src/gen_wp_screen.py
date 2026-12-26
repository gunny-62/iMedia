"""Generates wp_ui_gen.h:
  1. FRAG_WP_PAGE_BG: always-visible background layer with 6 Sprite-wrapped portrait cards (PAN_WpCardBg0..5, 3 rows x 2 cols).
     Each card renders a 384x612 true-aspect portrait photo (128x204 texels at exact 3.000 px/texel isotropic 1:1 scale via
     two seamlessly feathered 384x384 128x128 BC7 tiles — ZERO stretching!) wrapped tightly by a curved rounded #0A84FF
     selection border (400x628, radius=40/36), translated smoothly at 60-120 FPS via Scaleform DisplayObject::SetMatrix.
  2. FRAG_WP_PAGE_PANEL: single continuous-scrolling Wallpaper page inside SCRN_App_Settings_Main (864x1536), featuring
     inline separated section headers (Custom Wallpapers -> Shared Gallery -> Stock Wallpapers), active blue checkmark
     badges, moving right-edge scrollbar thumb, opaque z-top header (< Wallpaper) & flush bottom bar (no top filter tabs,
     no pagination buttons).
  3. FRAG_SET_WP_VAL: right-side '<Active Wallpaper>  >' value label for the Main Settings 'Wallpaper' row.
  4. FRAG_OP_OPEN_WP_CLEAN: ScriptEventOp('CELLPHONE', 'IMEDIA_OPEN_WP') + FRAG_BIND_MAIN_SETFOCUS_DUAL ({0: eq_idx, 3: wp_idx}).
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
from phonekit.rbftree import S, serialize

MODEL_PG  = "PhoneEqPage"
MODEL_WP0 = "PhoneWp0"
MODEL_WP1 = "PhoneWp1"
MODEL_WP2 = "PhoneWp2"

P_PAGE_OPEN   = MODEL_PG + "._widgetHeaderText"       # 0 = Main Settings, 1 = Equalizer, 2 = Custom Wallpaper Page
P_FOCUS_PAGE  = MODEL_PG + "._widgetSubheaderText"    # 2 = BTN_WpCanvas; 0 = EQ row, 3 = WP row on Main Settings

# Per-card state (6 ring-mapped virtual slots 0..5 across 3 visible rows):
#   0 = hidden
#   1 = visible (unfocused, not active)
#   2 = visible + focused (lights rounded #0A84FF selection border!)
#   3 = visible + active  (shows top-right blue active badge!)
#   4 = visible + focused + active (both rounded #0A84FF border and blue active badge!)
CARD_STATE_PATHS = [
    MODEL_WP0 + "._widgetHeaderText",      # Card 0
    MODEL_WP0 + "._widgetSubheaderText",   # Card 1
    MODEL_WP1 + "._widgetHeaderText",      # Card 2
    MODEL_WP1 + "._widgetSubheaderText",   # Card 3
    MODEL_WP2 + "._widgetHeaderText",      # Card 4
    MODEL_WP2 + "._widgetSubheaderText",   # Card 5
]

# 6 RawText string slots across PhoneWp0..2:
P_SEC_HDR_0   = MODEL_WP0 + "._widgetHeaderRawText"   # Inline Section 0: "Custom Wallpapers   (4)"
P_SEL_TITLE   = MODEL_WP0 + "._widgetSubheaderRawText"# Bottom bar title: "lines.jpg   •   Active"
P_FOOTER_HINT = MODEL_WP1 + "._widgetHeaderRawText"   # Bottom bar hint:  "A: Apply Wallpaper   |   X: Delete   |   B: Back"
P_SEC_HDR_1   = MODEL_WP1 + "._widgetSubheaderRawText"# Inline Section 1: "Shared Gallery   (59)"
P_ROW_VAL_TXT = MODEL_WP2 + "._widgetHeaderRawText"   # Main Settings Wallpaper row right value: "lines.jpg  >"
P_SEC_HDR_2   = MODEL_WP2 + "._widgetSubheaderRawText"# Inline Section 2: "Stock Wallpapers   (25)"

SEC_HDR_PATHS = [P_SEC_HDR_0, P_SEC_HDR_1, P_SEC_HDR_2]

# 12 borrowed 128x128 BC7 UI textures (6 cards x Top/Bot 384x384 tiles, 100% unused outside iMedia while Settings is open)
CARD_TEX_TOP = [
    "vehicle_pick_up_bed",
    "vehicle_anchor",
    "vehicle_suspension",
    "vehicle_searchlight",
    "vehicle_tow",
    "vehicle_underglow",
]
CARD_TEX_BOT = [
    "vehicle_weapon_minigun",
    "vehicle_weapon_rocket",
    "vehicle_weapon_lmg",
    "vehicle_hook",
    "vehicle_trailer",
    "vehicle_searchlight_off",
]

# Exact 3.000 px/texel isotropic portrait card geometry inside 864 x 1536 phone canvas:
#   Photo = 384 x 612 (128 x 204 texels * 3.000 px/texel in both X & Y -> ZERO aspect stretching!)
#   Top 384x384 tile = rows [0..127] at (8, 8); Bottom 384x384 tile = rows [76..203] at (8, 8 + 228) [76 * 3 = 228 exact!]
#   Curved selection ring = 400 x 628 (4px #0A84FF outer ring + 4px clean inner rim) locked 100% flush to photo!
IMG_W     = 384
IMG_H     = 612
BOT_OFF_Y = 228
RING_PAD  = 8
CARD_W    = IMG_W + RING_PAD * 2   # 400
CARD_H    = IMG_H + RING_PAD * 2   # 628

EV_OPEN_WP  = "IMEDIA_OPEN_WP"
EV_WP_FOCUS = "IMEDIA_WP_ROW_FOCUS"
EV_WP_APPLY = "IMEDIA_WP_APPLY"
EV_WP_CFOC  = "IMEDIA_WP_CANVAS_FOC"


def joaat_lc(s):
    return joaat(s.lower())


def sprite_beh():
    return ui.ITEM("rage__fwuiDisplayObjectBehavior", ui.V("SymbolName", "flash.display.Sprite"))


def scroll_drv_beh(name):
    return ui.ITEM("uiTextAutoscrollBehavior", ui.V("Name", name),
                   ui.V("InitialWaitTime", "MARQUEE_INITIAL_WAIT_TIME"),
                   ui.V("ReverseWaitTime", "MARQUEE_REVERSE_WAIT_TIME"),
                   ui.V("AccelerationTime", "MARQUEE_ACCELERATION_TIME"),
                   ui.V("DecelerationTime", "MARQUEE_DECELERATION_TIME"))


def scroll_drv_node(node_name, beh_name):
    return ui.label(node_name, ".", "WIDGET_SUBHEADER_TEXT",
                    ui.LP(w=4, h=4, ha="HALIGN_LEFT", va="VALIGN_TOP"),
                    color="COLOR_IM_WP_BG", size=6,
                    behaviors=[scroll_drv_beh(beh_name)])


def build_wp_page_bg():
    """Always-visible layer (no Visible=False!) so all 12 UIImage textures mount on GPU when Settings opens.
    Each PAN_WpCardBg{0..5} is a Sprite at resting (0, 0) translated smoothly at 60-120 FPS by Scaleform SetMatrix."""
    kids_ = [
        ui.rect("RECT_WpCanvasBg", color="COLOR_IM_WP_BG", lp=ui.FILL(),
                binding=ui.bind_alpha(P_PAGE_OPEN, {2: 100}, default=0)),
    ]
    for i in range(6):
        vpath = CARD_STATE_PATHS[i]
        foc_outer = ui.rect(
            f"RECT_WpFocOuter{i}", color="COLOR_PHONE_OS_BLUE", radius=40,
            lp=ui.LP(w=CARD_W, h=CARD_H, ha="HALIGN_LEFT", va="VALIGN_TOP"),
            binding=ui.bind_alpha(vpath, {2: 100, 4: 100}, default=0)
        )
        foc_inner = ui.rect(
            f"RECT_WpFocInner{i}", color="COLOR_IM_WP_BG", radius=36,
            lp=ui.LP(w=CARD_W - 8, h=CARD_H - 8, ha="HALIGN_LEFT", va="VALIGN_TOP", m=(4, 4, 0, 0)),
            binding=ui.bind_alpha(vpath, {2: 100, 4: 100}, default=0)
        )
        img_top = ui.image(
            f"IMG_WpThumbTop{i}", CARD_TEX_TOP[i],
            ui.LP(w=IMG_W, h=IMG_W, ha="HALIGN_LEFT", va="VALIGN_TOP", m=(RING_PAD, RING_PAD, 0, 0)),
            binding=ui.bind_alpha(vpath, {1: 100, 2: 100, 3: 100, 4: 100}, default=0)
        )
        img_bot = ui.image(
            f"IMG_WpThumbBot{i}", CARD_TEX_BOT[i],
            ui.LP(w=IMG_W, h=IMG_W, ha="HALIGN_LEFT", va="VALIGN_TOP", m=(RING_PAD, RING_PAD + BOT_OFF_Y, 0, 0)),
            binding=ui.bind_alpha(vpath, {1: 100, 2: 100, 3: 100, 4: 100}, default=0)
        )
        drv = scroll_drv_node(f"TXT_WpDrvBg{i}", f"wp_bg_{i}")
        kids_.append(
            ui.panel(f"PAN_WpCardBg{i}", [foc_outer, foc_inner, img_top, img_bot, drv],
                     ui.LP(w=CARD_W, h=CARD_H, ha="HALIGN_LEFT", va="VALIGN_TOP"),
                     behaviors=[sprite_beh()])
        )
    return ui.panel("PAN_IMedia_WpPageBg", kids_, ui.FILL(), behaviors=[sprite_beh()])


def make_inline_sec_header(h):
    """Inline section banner ('Custom Wallpapers', 'Shared Gallery', 'Stock Wallpapers') that scrolls smoothly inline."""
    elems = []
    if h > 0:
        elems.append(
            ui.rect(f"RECT_WpSecRule{h}", color="COLOR_GRAY_MID", alpha=22, radius=1,
                    lp=ui.LP(w=812, h=2, ha="HALIGN_CENTER", va="VALIGN_TOP", m=(0, 2, 0, 0)))
        )
    elems.append(
        ui.label(f"TXT_WpSecHdr{h}", " ", "WIDGET_HEADER_TEXT",
                 ui.LP(w=804, h=46, ha="HALIGN_LEFT", va="VALIGN_TOP", m=(32, 16, 0, 0)),
                 color="COLOR_PURE_BLACK", size=30, ellipsis=True, halign="LEFT",
                 binding=ui.bind_text(SEC_HDR_PATHS[h]))
    )
    elems.append(scroll_drv_node(f"TXT_WpDrvHdr{h}", f"wp_hdr_{h}"))
    return ui.panel(f"PAN_WpSecHdr{h}", elems,
                    ui.LP(w=864, h=68, ha="HALIGN_LEFT", va="VALIGN_TOP"),
                    behaviors=[sprite_beh()])


def make_active_badge_wrap(i):
    """Active blue circle + white ring badge glued to top-right corner of card slot i via 60-120 FPS SetMatrix.
    Uses bind_alpha({3: 100, 4: 100}, default=0) with NO Visible=False so Scaleform updates it instantaneously on Apply!"""
    vpath = CARD_STATE_PATHS[i]
    chk_outer = ui.rect(f"RECT_WpChkOut{i}", color="COLOR_PURE_WHITE", radius=25,
                        lp=ui.LP(w=50, h=50, ha="HALIGN_RIGHT", va="VALIGN_TOP", m=(0, 22, 22, 0)),
                        binding=ui.bind_alpha(vpath, {3: 100, 4: 100}, default=0))
    chk_inner = ui.rect(f"RECT_WpChkIn{i}", color="COLOR_PHONE_OS_BLUE", radius=21,
                        lp=ui.LP(w=42, h=42, ha="HALIGN_RIGHT", va="VALIGN_TOP", m=(0, 26, 26, 0)),
                        binding=ui.bind_alpha(vpath, {3: 100, 4: 100}, default=0))
    chk_txt = ui.label(f"TXT_WpChk{i}", "ON", "WIDGET_HEADER_TEXT",
                       ui.LP(w=42, h=42, ha="HALIGN_RIGHT", va="VALIGN_TOP", m=(0, 27, 26, 0)),
                       color="COLOR_PURE_WHITE", size=17, halign="CENTER",
                       binding=ui.bind_alpha(vpath, {3: 100, 4: 100}, default=0))
    drv = scroll_drv_node(f"TXT_WpDrvAct{i}", f"wp_act_{i}")
    return ui.panel(f"PAN_WpActWrap{i}", [chk_outer, chk_inner, chk_txt, drv],
                    ui.LP(w=CARD_W, h=CARD_H, ha="HALIGN_LEFT", va="VALIGN_TOP"),
                    behaviors=[sprite_beh()])


def build_wp_page_panel():
    # 1. Scrolling foreground items (drawn UNDER opaque header & footer so they clip cleanly at y=96 and y=1400!)
    fg_scrolling = [make_inline_sec_header(h) for h in range(3)] + [make_active_badge_wrap(i) for i in range(6)]

    # 2. Right-edge subtle scrollbar track + moving thumb pill (matches the game's stock Wallpaper screen)
    scroll_track = ui.rect("RECT_WpScrollTrack", color="COLOR_GRAY_MID", alpha=18, radius=4,
                           lp=ui.LP(w=8, h=1288, ha="HALIGN_RIGHT", va="VALIGN_TOP", m=(0, 104, 8, 0)))
    thumb_pill = ui.rect("RECT_WpScrollThumb", color="COLOR_GRAY_MID", alpha=68, radius=4,
                         lp=ui.LP(w=8, h=96, ha="HALIGN_RIGHT", va="VALIGN_TOP", m=(0, 0, 8, 0)))
    scroll_thumb = ui.panel("PAN_WpScrollThumb", [thumb_pill, scroll_drv_node("TXT_WpDrvThumb", "wp_thumb")],
                            ui.LP(w=864, h=96, ha="HALIGN_LEFT", va="VALIGN_TOP"),
                            behaviors=[sprite_beh()])

    # 3. Single focusable/selectable controller so A/Cross triggers IMEDIA_WP_APPLY natively and B/Circle returns to Settings
    foc_ev = ui.ITEM("uiFocusedScriptEventBehavior", ui.V("Name", "focus"),
                     ui.V("EventChannel", "CELLPHONE"), ui.V("HashParameter", ui.event(EV_WP_CFOC)))
    canvas_hit = ui.rect("RECT_WpCanvasHit", color="COLOR_PURE_WHITE", alpha=0, lp=ui.FILL())
    canvas_btn = ui.panel("BTN_WpCanvas", [canvas_hit],
                          ui.LP(w=864, h=1304, ha="HALIGN_LEFT", va="VALIGN_TOP", m=(0, 96, 0, 0)),
                          behaviors=[ui.focusable(), foc_ev, ui.selectable(ui.event(EV_WP_APPLY))])
    sf_beh = ui.ITEM("uiSetFocusOnNavigableBehavior", ui.V("Name", "setFocus"))
    sf_bind = ui.bind_map("BehaviorSet.Behaviors.setFocus.FocusIndex", P_FOCUS_PAGE, {2: 0}, default=63)
    nav_wrap = ui.panel("PAN_WpNavWrap", [canvas_btn], ui.FILL(),
                        behaviors=[ui.take_flag(ui.nav("NAV_FLAGS_RAYCAST")), sf_beh],
                        binding=sf_bind)

    # 4. Opaque z-top Header (y = 0..96) — cleanly clips cards & section headers scrolling off the top!
    hdr_bg = ui.rect("RECT_WpHeader", color="COLOR_PURE_WHITE", lp=ui.FILL())
    hdr_line = ui.rect("RECT_WpHdrLine", color="COLOR_IM_WP_BG",
                       lp=ui.LP(w=864, h=3, ha="HALIGN_CENTER", va="VALIGN_BOTTOM"))
    hdr_back = ui.label("TXT_WpBackChev", "<", "WIDGET_HEADER_TEXT",
                        ui.LP(w=64, h=96, ha="HALIGN_LEFT", va="VALIGN_CENTER", m=(34, 0, 0, 0)),
                        color="COLOR_PHONE_OS_BLUE", size=44, halign="LEFT")
    hdr_txt = ui.label("TXT_WpHeader", "Wallpaper", "WIDGET_HEADER_TEXT", ui.CENTER(460, 96),
                       color="COLOR_PURE_BLACK", size=38, halign="CENTER")
    hdr_pan = ui.panel("PAN_WpHeader", [hdr_bg, hdr_line, hdr_back, hdr_txt],
                       ui.LP(w=864, h=96, ha="HALIGN_CENTER", va="VALIGN_TOP"))

    # 5. Opaque z-top Bottom Bar (y = 1400..1536, flush with bottom of 864x1536 phone screen — cleanly clips peeking cards!)
    foot_bg = ui.rect("RECT_WpFooterBg", color="COLOR_PURE_WHITE", lp=ui.FILL())
    foot_line = ui.rect("RECT_WpFootLine", color="COLOR_IM_WP_BG",
                        lp=ui.LP(w=864, h=3, ha="HALIGN_CENTER", va="VALIGN_TOP"))
    foot_title = ui.label("TXT_WpSelTitle", "Wallpaper", "WIDGET_HEADER_TEXT",
                          ui.LP(w=796, h=46, ha="HALIGN_CENTER", va="VALIGN_TOP", m=(0, 18, 0, 0)),
                          color="COLOR_PURE_BLACK", size=34, ellipsis=True, halign="CENTER",
                          binding=ui.bind_text(P_SEL_TITLE))
    foot_hint = ui.label("TXT_WpFooterHint", "A: Apply Wallpaper   |   X: Delete   |   B: Back",
                         "WIDGET_SUBHEADER_TEXT",
                         ui.LP(w=796, h=34, ha="HALIGN_CENTER", va="VALIGN_TOP", m=(0, 72, 0, 0)),
                         color="COLOR_GRAY_MID", size=22, fit=True, halign="CENTER",
                         binding=ui.bind_text(P_FOOTER_HINT))
    footer_pan = ui.panel("PAN_WpFooter", [foot_bg, foot_line, foot_title, foot_hint],
                          ui.LP(w=864, h=136, ha="HALIGN_CENTER", va="VALIGN_BOTTOM"))

    root = ui.panel("PAN_IMedia_WpPage",
                    fg_scrolling + [scroll_track, scroll_thumb, nav_wrap, hdr_pan, footer_pan],
                    ui.FILL(),
                    behaviors=[ui.nav(None)],
                    binding=ui.bind_if("Visible", P_PAGE_OPEN, 2))
    set_bool(root, "Visible", False)
    return root


def build_wp_row_val():
    lbl = ui.label("TXT_IMWpVal", "Default  >", "WIDGET_SUBHEADER_TEXT",
                   ui.LP(ha="HALIGN_RIGHT", va="VALIGN_CENTER"),
                   color="COLOR_PURE_BLACK", size=28, ellipsis=True, halign="RIGHT",
                   binding=ui.bind_text(P_ROW_VAL_TXT))
    return ui.panel("PAN_IMediaWpVal", [lbl],
                    ui.LP(w=360, h=52, ha="HALIGN_RIGHT", va="VALIGN_CENTER", m=(0, 0, 28, 0)))


def build_open_wp_op():
    return S("ScriptEventOp", ui.V("EventChannel", "CELLPHONE"), ui.V("HashParameter", EV_OPEN_WP))


def build_main_setfocus_bind_dual():
    return ui.bind_map("BehaviorSet.Behaviors.setFocus.FocusIndex", P_FOCUS_PAGE, {0: 5, 3: 6}, default=63)


def check_binding_limits(*trees):
    c = collections.Counter()
    for t in trees:
        for it in find([t], lambda n: n[1] == "BindingSetup"):
            p = [text(x) for x in it[3] if x[0] == "S" and x[1] == "Path"]
            if p and "." in p[0] and not p[0].startswith("^"):
                c[p[0]] += 1
    print("Wallpaper UI binding counts:", dict(c))
    for k, cnt in c.items():
        assert cnt <= 28, f"FATAL: {k} has {cnt} bindings (max 32!)"


def c_arr(name, data):
    return "static const uint8_t %s[%d] = {%s};\nstatic const uint32_t %s_len = %du;\n" % (
        name, len(data), ",".join(str(b) for b in data), name, len(data))


def main():
    wp_bg = build_wp_page_bg()
    wp_pan = build_wp_page_panel()
    wp_rowv = build_wp_row_val()
    wp_op = build_open_wp_op()
    sf_dual = build_main_setfocus_bind_dual()

    check_binding_limits(wp_bg, wp_pan, wp_rowv, sf_dual)

    b_bg = serialize(None, [wp_bg])
    b_pan = serialize(None, [wp_pan])
    b_rowv = serialize(None, [wp_rowv])
    b_op = serialize(None, [wp_op])
    b_sf = serialize(None, [sf_dual])

    out = os.path.join(os.path.dirname(__file__), "wp_ui_gen.h")
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write("// Auto-generated by gen_wp_screen.py: single continuous-scrolling Wallpaper Page with inline section headers\n")
        f.write("#pragma once\n#include <stdint.h>\n\n")
        f.write("#define WP_UI_MODEL_HASH_0 0x%08Xu /* joaat_cs(\"%s\") */\n" % (joaat(MODEL_WP0), MODEL_WP0))
        f.write("#define WP_UI_MODEL_HASH_1 0x%08Xu /* joaat_cs(\"%s\") */\n" % (joaat(MODEL_WP1), MODEL_WP1))
        f.write("#define WP_UI_MODEL_HASH_2 0x%08Xu /* joaat_cs(\"%s\") */\n" % (joaat(MODEL_WP2), MODEL_WP2))
        f.write("#define HASH_IMEDIA_OPEN_WP_CLEAN 0x%08Xu\n" % joaat_lc(EV_OPEN_WP))
        f.write("#define HASH_IMEDIA_OPEN_WP_LEGACY 0x%08Xu\n" % joaat(EV_OPEN_WP))
        f.write("#define HASH_IMEDIA_WP_ROW_FOCUS 0x%08Xu\n" % joaat_lc(EV_WP_FOCUS))
        f.write("#define HASH_IMEDIA_WP_APPLY 0x%08Xu\n" % joaat_lc(EV_WP_APPLY))
        f.write("#define HASH_IMEDIA_WP_CANVAS_FOC 0x%08Xu\n" % joaat_lc(EV_WP_CFOC))
        f.write("#ifndef WP_UI_NO_BLOBS\n")
        f.write(c_arr("FRAG_WP_PAGE_BG", b_bg))
        f.write(c_arr("FRAG_WP_PAGE_PANEL", b_pan))
        f.write(c_arr("FRAG_SET_WP_VAL", b_rowv))
        f.write(c_arr("FRAG_OP_OPEN_WP_CLEAN", b_op))
        f.write(c_arr("FRAG_BIND_MAIN_SETFOCUS_DUAL", b_sf))
        f.write("#endif\n")
    print(f"Generated {out} (bg={len(b_bg)}, pan={len(b_pan)}, rowv={len(b_rowv)})")


if __name__ == "__main__":
    main()
