# K Pad 2 iPadOS-style grid — baseline

Device: REDMI K Pad 2 (yili), HyperOS 4.0.4.0.XAKCNXM.D02, root SukiSU v3.0.0 (LKM), Zygisk = NyaZygisk v2.5.
Screen: 3008×1880 landscape / 1880×3008 portrait, 403 ppi.

## Landscape baseline (3008×1880)

- Grid: 6 columns × 4 rows.
- Cell pitch: 359 px (22.6 mm).
- Icon item view: 348×359 px (includes label); folder 359×359.
- Icon glyph: ≈167 px (10.5 mm), taken from Dock icon 167×167; home glyph still to verify.
- Side margin to cell: 428 / 426 px (26.9 mm).
- Side margin to glyph: ≈518 px (32.6 mm).
- Icon cell block: 428–2582 px = 2154 px (71.6% width).
- Glyph block: 5×359 + 167 = 1962 px (65.2% width).
- Widget 2×2: 1146–1864 × 92–810 px.
- Icon rows: 810–1528 px; page dots 1527–1576; Dock 1610–1835.
- Dock icons: 167×167.

## Portrait baseline (1880×3008)

- Grid: 4 columns × 6 rows.
- Cell pitch: 359 px both axes.
- Icon item view: 347×359; folder 358×359.
- Icon glyph: ≈167 px (same as landscape).
- Cell column origin: 223 px; columns 223–581, 587–934, 946–1293, 1304–1652.
- Side margin to cell: 222 / 228 px (13.9 mm).
- Side margin to glyph: ≈312 px (19.6 mm).
- Icon cell block: 4×359 = 1436 px (76.4% width).
- Glyph block: 3×359 + 167 = 1244 px (66.2% width).
- Grid origin y: 338 px; widget 2×2 at 940–1657 × 338–1056.
- Icon rows: row 4 1414–1773, row 5 1773–2132, row 6 2132–2491; row 3 (1056–1415) is empty on page 1.
- Page dots: 2573–2621; Dock 2738–2963.
- Dock icons: 121×121.

## Comparison to iPadOS (proportional)

- Landscape target: glyph block 75% width; icon ~201 px (12.7 mm); cellW ~411 px; originX ~372 px; cellH ~392 px.
  - Stock landscape glyph block 65.2% → needs widening; custom hook required for cellW/originX.
- Portrait target: glyph block ~66%; icon ~192 px (12.1 mm); stock pitch 359 px and origin 223 px already produce 66.2%.
  - Portrait only needs the icon glyph enlarged to ~192 px; no geometry change needed.
- A single icon size ~192–196 px works for both orientations; landscape hook keeps portrait geometry unchanged.

## Root status

- SukiSU modules: 0 (Zygisk implementation is built-in NyaZygisk v2.5, not a module).
- LSPosed/Vector: not installed (to verify if needed).
- Safe mode: Volume Down ×3 at first boot screen (KernelSU/SukiSU rescue).

## TODO instrumentation

- Get launcher version/base (com.miui.home APK versionName) before installing any launcher-patching module.
- Verify home icon glyph bounds (child ImageView) via full hierarchy/UIAutomator dump or screenshot.
