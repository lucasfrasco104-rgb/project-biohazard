#!/usr/bin/env python3
"""Render fiel do visual amarelo slim AAA implementado no Launcher.

NAO e screenshot de emulador (este ambiente nao tem JDK/Android SDK/
emulador) e NAO e montagem/IA: cores sao lidas das constantes COL_*
de Launcher.java, textos de values-pt-rBR/strings.xml, o fundo e o
procedural slim do codigo (SlimBackgroundView, sem casa gerada) e as medidas (sidebar 138dp,
pesos 62/30, alturas 54/54/36dp, linhas slim) espelham o layout
programatico implementado, na escala de referencia 960x432dp ->
2400x1080px (dp = 2.5px). Valores exibidos sao os padroes do codigo
(ex.: DXVK 3.2.1, musica 100%) ou exemplo de estado rotulado.

Uso: python3 tools/render_amarelo_slim.py <dir-saida>
"""
import base64
import io
import pathlib
import re
import sys
import xml.etree.ElementTree as ET

from PIL import Image, ImageDraw, ImageFont

ROOT = pathlib.Path(__file__).resolve().parent.parent
W, H, DP = 2400, 1080, 2.5
F = "/usr/share/fonts/truetype/noto/"


def font(name, sp):
    return ImageFont.truetype(F + name, int(sp * DP))


REG = lambda sp: font("NotoSans-Regular.ttf", sp)
BOLD = lambda sp: font("NotoSans-Bold.ttf", sp)
MED = lambda sp: font("NotoSans-Medium.ttf", sp)

# --- cores reais do codigo ---
java = (ROOT / "android/app/src/main/java/ch/plum/re7recomp/Launcher.java").read_text()
COL = {}
for name, hexv in re.findall(r"(COL_\w+) = 0x([0-9A-Fa-f]{8})", java):
    v = int(hexv, 16)
    COL[name] = ((v >> 16) & 255, (v >> 8) & 255, v & 255, (v >> 24) & 255)
Y = COL["COL_AMBER"][:3]
Y2 = COL["COL_AMBER_LIGHT"][:3]
INK = COL["COL_INK"][:3]
TEXT = COL["COL_TEXT"][:3]
MUTED = COL["COL_MUTED"][:3]
CARD = COL["COL_CARD_GLASS"][:3]
MOSS = COL["COL_MOSS"][:3]

# --- textos reais pt-BR ---
S = {e.get("name"): (e.text or "") for e in ET.parse(
    ROOT / "android/app/src/main/res/values-pt-rBR/strings.xml").getroot()}


def s(key, *args):
    txt = S[key]
    for i, a in enumerate(args, 1):
        txt = txt.replace(f"%{i}$s", str(a)).replace(f"%{i}$d", str(a))
    return txt


def bg():
    # Fundo slim procedural do codigo (SlimBackgroundView): gradiente
    # escuro fino TL->BR, hairlines diagonais sutis, grao fino
    # deterministico e uma linha de acento amarela. Sem casa gerada,
    # sem foto/video.
    im = Image.new("RGBA", (W, H))
    px = im.load()
    stops = [(0.0, (23, 20, 12)), (0.55, (11, 10, 8)), (1.0, (5, 5, 4))]
    for y in range(H):
        for x in range(W):
            t = (x / W + y / H) / 2
            for (t0, c0), (t1, c1) in zip(stops, stops[1:]):
                if t0 <= t <= t1:
                    f = (t - t0) / (t1 - t0)
                    px[x, y] = tuple(int(c0[i] + (c1[i] - c0[i]) * f)
                                     for i in range(3)) + (255,)
                    break
    d = ImageDraw.Draw(im, "RGBA")
    step = int(46 * DP)
    for x in range(-H, W, step):
        d.line([x, H, x + H * 0.45, 0], fill=(245, 233, 200, 7), width=1)
    seed = 0x5EEDB10C7
    for _ in range(900):
        seed = (seed * 6364136223846793005 + 1442695040888963407) % (1 << 64)
        gx = ((seed >> 33) % 10000) / 10000 * W
        seed = (seed * 6364136223846793005 + 1442695040888963407) % (1 << 64)
        gy = ((seed >> 33) % 10000) / 10000 * H
        d.point((gx, gy), fill=(255, 255, 255, 10))
    ax = W * 0.78
    for y in range(int(H * 0.08), int(H * 0.92)):
        f = 1 - abs(y / H - 0.5) * 2
        d.point((ax, y), fill=Y + (int(102 * max(0, f)),))
        d.point((ax + 1, y), fill=Y + (int(102 * max(0, f)),))
    # sideShade suave do codigo
    ov = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    op = ov.load()
    stops_a = [(0.0, 120), (0.42, 70), (0.72, 18), (1.0, 0)]
    for x in range(W):
        t = x / W
        for (t0, a0), (t1, a1) in zip(stops_a, stops_a[1:]):
            if t0 <= t <= t1:
                a = int(a0 + (a1 - a0) * (t - t0) / (t1 - t0))
                break
        for y in range(H):
            op[x, y] = (5, 5, 4, a)
    return Image.alpha_composite(im, ov)

NAV = [s("nav_home"), s("settings_tab_graphics"), s("settings_tab_performance"),
       s("nav_driver"), s("settings_tab_data"),
       s("settings_tab_tools"), s("nav_quick")]
SIDEBAR = int(138 * DP)          # dp(138) no codigo
MAIN_W = int((W - SIDEBAR) * 62 / 92)   # pesos 62/30
MAIN_X = SIDEBAR
PAD = int(20 * DP)


def sidebar(d, selected):
    d.rectangle([0, 0, SIDEBAR, H], fill=(10, 10, 9, 230))
    x = int(14 * DP)
    y = int(16 * DP)
    d.text((x, y), "BIOHAZARD", font=BOLD(17), fill=TEXT)
    y += int(24 * DP)
    d.text((x, y), "7  ANDROID EDITION", font=BOLD(11), fill=Y2)
    y += int(16 * DP)
    d.text((x, y), "v1.0.15", font=REG(10), fill=MUTED)
    y += int(18 * DP)
    d.rectangle([x, y, x + int(34 * DP), y + 5], fill=Y)
    y += int(14 * DP)
    for i, label in enumerate(NAV):
        sel = i == selected
        if sel:
            d.rounded_rectangle([x - 8, y, SIDEBAR - int(10 * DP),
                                 y + int(34 * DP)], radius=8,
                                fill=MOSS, outline=Y + (140,), width=2)
        d.text((x + int(10 * DP), y + int(9 * DP)), f"{i+1:02d}",
               font=REG(10), fill=Y2 if sel else MUTED)
        d.text((x + int(34 * DP), y + int(7 * DP)), label,
               font=BOLD(12) if sel else REG(12),
               fill=Y2 if sel else TEXT)
        y += int(36 * DP)
    d.text((x, H - int(28 * DP)), "v1.0.15", font=REG(10), fill=MUTED)


def slim_row(d, x, y, w, label, caption, value=None):
    d.rectangle([x, y, x + 8, y + int(46 * DP)], fill=Y)
    tx = x + int(14 * DP)
    d.text((tx, y + 4), label, font=MED(14), fill=TEXT)
    if value:
        vw = d.textlength(value, font=BOLD(13))
        d.text((x + w - vw - int(10 * DP), y + 6), value,
               font=BOLD(13), fill=Y2)
    if caption:
        cap = caption
        while d.textlength(cap, font=REG(11)) > w - int(30 * DP) and len(cap) > 4:
            cap = cap[:-2]
        if cap != caption:
            cap = cap.rstrip() + "…"
        d.text((tx, y + int(24 * DP)), cap, font=REG(11), fill=MUTED)
    ly = y + int(46 * DP)
    d.line([tx, ly, x + w, ly], fill=(245, 233, 200, 70), width=2)
    return ly + int(5 * DP)


def header(d, idx, title, sub):
    x = MAIN_X + PAD
    y = int(14 * DP)
    d.text((x, y), f"{idx+1:02d} — {NAV[idx].upper()}", font=BOLD(10), fill=Y)
    y += int(16 * DP)
    d.text((x, y), title, font=REG(27), fill=TEXT)
    y += int(38 * DP)
    d.text((x, y), sub, font=REG(11), fill=MUTED)
    y += int(20 * DP)
    d.rectangle([x, y, x + int(52 * DP), y + 5], fill=Y)
    return x, y + int(14 * DP)


def footer(d):
    d.text((MAIN_X + PAD, H - 34),
           "Render fiel do código implementado · sem emulador neste ambiente · valores padrão/exemplo",
           font=REG(9), fill=(170, 164, 150))


def grad_rect(im, box, c1, c2, radius=10):
    x0, y0, x1, y1 = box
    g = Image.new("RGB", (x1 - x0, y1 - y0))
    gd = ImageDraw.Draw(g)
    for x in range(g.width):
        t = x / max(1, g.width)
        gd.line([(x, 0), (x, g.height)],
                fill=tuple(int(c1[i] + (c2[i] - c1[i]) * t) for i in range(3)))
    mask = Image.new("L", g.size, 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, g.width, g.height],
                                           radius=radius, fill=255)
    im.paste(g, (x0, y0), mask)


def home():
    im = bg()
    d = ImageDraw.Draw(im, "RGBA")
    sidebar(d, 0)
    x, y = header(d, 0, s("hero_home_title"), s("hero_home_sub"))
    # flow pill
    flow = s("hero_flow").replace("● ","")
    fw = d.textlength(flow, font=BOLD(11)) + int(28 * DP)
    fx = MAIN_X + MAIN_W - int(14 * DP) - fw
    d.rounded_rectangle([fx, int(30 * DP), fx + fw, int(58 * DP)],
                        radius=14, fill=(42, 32, 5, 230), outline=Y + (140,), width=2)
    d.text((fx + int(14 * DP), int(37 * DP)), flow, font=BOLD(11), fill=Y2)
    w = MAIN_W - PAD - int(14 * DP)
    # status pill (valores reais de exemplo de estado)
    d.rounded_rectangle([x, y, x + w, y + int(28 * DP)], radius=14,
                        fill=CARD + (200,), outline=(245, 233, 200, 60), width=2)
    d.text((x + int(10 * DP), y + int(6 * DP)),
           "v1.0.15  ·  GPU: Mali-G57  ·  Cache JIT: —  ·  Driver: PanVK FristOneRR",
           font=REG(11), fill=TEXT)
    y += int(36 * DP)
    d.text((x, y), s("nav_home_sub"), font=REG(11), fill=MUTED)
    y += int(20 * DP)
    # 1 arquivos (amarelo cheio) + ZIP
    fw1 = int(w * 3.2 / 4.2) - int(4 * DP)
    grad_rect(im, (x, y, x + fw1, y + int(50 * DP)), Y, Y2)
    d = ImageDraw.Draw(im, "RGBA")
    d.text((x + int(16 * DP), y + int(8 * DP)), s("hero_files"),
           font=BOLD(17), fill=INK)
    d.text((x + int(16 * DP), y + int(34 * DP)), s("hero_files_sub"),
           font=REG(10), fill=(74, 58, 5))
    zx = x + fw1 + int(8 * DP)
    d.rounded_rectangle([zx, y, x + w, y + int(50 * DP)], radius=10,
                        fill=CARD + (224,), outline=Y + (140,), width=2)
    d.text((zx + int(14 * DP), y + int(10 * DP)), s("hero_pack_zip"),
           font=BOLD(13), fill=Y2)
    d.text((zx + int(14 * DP), y + int(34 * DP)), s("hero_pack_sub"),
           font=REG(10), fill=MUTED)
    y += int(58 * DP)
    # 2 compilar (outline) + 3 iniciar (branco)
    hw = (w - int(8 * DP)) // 2
    d.rounded_rectangle([x, y, x + hw, y + int(50 * DP)], radius=10,
                        fill=CARD + (224,), outline=Y + (140,), width=2)
    d.text((x + int(14 * DP), y + int(8 * DP)), s("hero_compile"),
           font=BOLD(15), fill=TEXT)
    cap = s("hero_compile_sub")
    while d.textlength(cap, font=REG(10)) > hw - int(24 * DP):
        cap = cap[:-2]
    d.text((x + int(14 * DP), y + int(34 * DP)), cap.rstrip() + "…",
           font=REG(10), fill=MUTED)
    grad_rect(im, (x + hw + int(8 * DP), y, x + w, y + int(50 * DP)),
              (247, 243, 232), (255, 255, 255))
    d = ImageDraw.Draw(im, "RGBA")
    d.text((x + hw + int(22 * DP), y + int(8 * DP)), s("hero_play"),
           font=BOLD(16), fill=INK)
    d.text((x + hw + int(22 * DP), y + int(34 * DP)), s("hero_play_sub"),
           font=REG(10), fill=(90, 85, 74))
    y += int(58 * DP)
    # jogar agora
    d.rounded_rectangle([x, y, x + w, y + int(36 * DP)], radius=10,
                        fill=(42, 32, 5, 235), outline=Y, width=3)
    d.text((x + int(14 * DP), y + int(4 * DP)),
           s("hero_launch_now"), font=BOLD(15), fill=Y2)
    d.text((x + int(14 * DP), y + int(22 * DP)), s("hero_launch_now_sub"),
           font=REG(10), fill=MUTED)
    y += int(50 * DP)
    y = slim_row(d, x, y, w, s("hero_profile_mid"),
                 s("hero_profile_summary", "720", "Progressive", 30)
                 + "  ·  " + s("hero_profile_rec_mid"), None)
    y = slim_row(d, x, y, w, s("save_profile_hero", "Padrão"),
                 s("caption_save_profiles"))
    y = slim_row(d, x, y, w, s("hero_cache_pdata"),
                 s("opt_off") + " · " + s("qcap_pdata"))
    y = slim_row(d, x, y, w, "100% · " + s("hero_music"),
                 s("hero_music_volume_desc", 100))
    y = slim_row(d, x, y, w, s("btn_repo_github"), s("nav_home_sub"))
    footer(d)
    return im


def page(idx, title, sub, rows):
    im = bg()
    d = ImageDraw.Draw(im, "RGBA")
    sidebar(d, idx)
    x, y = header(d, idx, title, sub)
    w = MAIN_W - PAD - int(14 * DP)
    for label, caption, value in rows:
        if y > H - int(70 * DP):
            d.text((x, y), "(rola pra ver o resto)", font=REG(11), fill=Y2)
            break
        y = slim_row(d, x, y, w, label, caption, value)
    footer(d)
    return im


def main():
    out = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else ".")
    out.mkdir(parents=True, exist_ok=True)
    home().convert("RGB").save(out / "01-inicio-foto-real.jpg", quality=92)
    page(1, s("settings_tab_graphics"), s("settings_header_graphics_sub"), [
        (s("setting_preset", ""), s("caption_preset"), s("preset_balanced")),
        (s("setting_res", ""), s("caption_res"), s("res_720p")),
        (s("setting_aspect", ""), s("caption_aspect"), s("aspect_full")),
        (s("setting_interlaced", ""), s("caption_interlaced"), s("opt_auto")),
        (s("setting_fps", ""), s("caption_fps"), s("fps_30")),
        (s("setting_frame_queue", ""), s("caption_frame_queue"), s("fq_1")),
        (s("setting_tbdr_safe", ""), s("caption_tbdr_safe"), s("opt_on")),
        (s("setting_dxvk", ""), s("caption_dxvk"), s("dxvk_321")),
        (s("setting_async", ""), s("caption_async"), s("async_gpl")),
        (s("setting_vram", ""), s("caption_vram"), s("vram_1800")),
    ]).convert("RGB").save(out / "02-graficos-foto-real.jpg", quality=92)
    page(4, s("settings_tab_data"), s("settings_header_data_sub"), [
        (s("hero_files"), s("caption_import_folder"), None),
        (s("btn_import_pack"), s("caption_import_pack"), None),
        (s("btn_clear_jit_cache", "—"), s("caption_clear_jit"), None),
        (s("btn_clear_dxvk_cache", "—"), s("caption_clear_dxvk"), None),
        (s("btn_clear_mesa_cache", "—"), s("caption_clear_mesa"), None),
        (s("btn_import_optimized_cache"), s("caption_import_cache"), None),
        (s("btn_download_optimized_cache"), s("caption_download_cache"), None),
    ]).convert("RGB").save(out / "05-dados-e-cache-foto-real.jpg", quality=92)
    page(6, s("nav_quick"), s("settings_header_quick_sub"), [
        (s("quick_touch"), s("qcap_touch"), None),
        (s("quick_hud"), s("qcap_hud"), None),
        (s("quick_pdata"), s("qcap_pdata"), None),
        (s("quick_fps_cap"), s("qcap_fps"), None),
        (s("quick_save_cache"), s("qcap_savecache"), None),
        (s("quick_export_log"), s("qcap_export"), None),
        (s("qm_capture_png"), s("qcap_capture"), None),
        (s("quick_edit_layout"), s("qcap_edit"), None),
        (s("quick_reset_layout"), s("qcap_reset"), None),
        (s("quick_opacity_label"), s("qcap_opacity"), None),
    ]).convert("RGB").save(out / "07-menu-rapido-foto-real.jpg", quality=92)
    print("render ok ->", out)


if __name__ == "__main__":
    main()
