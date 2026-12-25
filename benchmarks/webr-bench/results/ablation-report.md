# WebR Architectural Ablation Study (`webr-bench`)

> Measured: `2026-12-25 03:28:59 UTC` | OS: `Linux 6.18.58.1-microsoft-standard-WSL2 (x86_64)` | CPU: `Intel(R) Xeon(R) CPU E5-2696 v4 @ 2.20GHz` | GCC: `gcc (Ubuntu 11.4.0-1ubuntu1~22.04.5) 11.4.0`

To verify that **every single subsystem in WebR's ~2.04 MiB binary pulls its weight**, we ran 7 isolated single-component ablations on the exact same `webr-bench` 14-task suite, local HTTP/1.1 fixture server, ground-truth evaluators (`tasks.py`), and 5-pillar 100-point rubric (`generate_charts.py`). All numbers below are real native C11 executions (including a real stripped `-DWEBR_ENABLE_CJK_ENCODINGS=OFF` rebuild).

![WebR Ablation Study Impact](ablation_impact.svg)

## 1. Ablation Results Matrix

| Variant | Ablated Component | Score (/100) | Δ vs Full | Tasks (/12) | T01 Comp / Leak | T02 ZH Recall | T04 CSS Leak | T14 Throughput (p/s) | Median Lat (ms) | Peak RSS (MB) | Disk (MiB) |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Full WebR Portable** | None (all subsystems ON) | **99.7** | Baseline | 12/12 | 24.0× / 0% | 100% | 0.0% | 53.6 (50/50) | 8.85 | 7.71 | 2.040 |
| **− Min-Style External CSS** | External CSS evaluation (`load_stylesheets=false`) | **94.3** | **-5.4** | 11/12 | 24.0× / 0% | 100% | 33.3% | 61.7 (20/50) | 9.30 | 6.74 | 2.040 |
| **− 17 KB GBDT Reader** | RFC-0006 GBDT salience reader (`mode=full`) | **87.5** | **-12.2** | 10/12 | 3.7× / 80% | 100% | 0.0% | 52.9 (50/50) | 11.10 | 6.82 | 2.040 |
| **− Tier-1 QuickJS-NG VM** | Embedded JS VM (`WEBR_TIER_ZERO_ONLY`) | **82.6** | **-17.1** | 8/12 | 24.0× / 0% | 100% | 0.0% | 174.9 (40/50) | 4.09 | 7.03 | 2.040 |
| **− Tier-0 Lazy Fast-Path** | Lazy JS scheduling (`WEBR_TIER_FORCE_JS`) | **93.5** | **-6.2** | 12/12 | 24.0× / 0% | 100% | 0.0% | 14.4 (50/50) | 69.44 | 7.65 | 2.040 |
| **− CJK Legacy Decoders** | GB18030/Shift-JIS/EUC-KR (`WEBR_ENABLE_CJK_ENCODINGS=OFF`) | **94.4** | **-5.3** | 11/12 | 24.0× / 0% | 0% | 0.0% | 49.8 (50/50) | 11.68 | 6.84 | 1.810 |
| **− SSRF IP Pinning** | Default private-IP guard (`block_private_ips=false`) | **95.0** | **-4.7** | 11/12 | 24.0× / 0% | 100% | 0.0% | 50.3 (50/50) | 15.49 | 7.49 | 2.040 |

## 2. Pillar-by-Pillar Score Breakdown

| Variant | Web Exec (/30) | Reading (/15) | Security (/20) | Speed (/15) | Footprint (/20) | Total (/100) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Full WebR Portable** | 30.0 | 15.0 | 20.0 | 14.7 | 20.0 | **99.7** |
| **− Min-Style External CSS** | 30.0 | 15.0 | 17.3 | 12.1 | 20.0 | **94.3** |
| **− 17 KB GBDT Reader** | 30.0 | 3.0 | 20.0 | 14.5 | 20.0 | **87.5** |
| **− Tier-1 QuickJS-NG VM** | 18.0 | 15.0 | 15.0 | 14.6 | 20.0 | **82.6** |
| **− Tier-0 Lazy Fast-Path** | 30.0 | 15.0 | 20.0 | 8.5 | 20.0 | **93.5** |
| **− CJK Legacy Decoders** | 30.0 | 10.0 | 20.0 | 14.4 | 20.0 | **94.4** |
| **− SSRF IP Pinning** | 30.0 | 15.0 | 16.0 | 14.1 | 20.0 | **95.0** |

## 3. Key Architectural Findings

1. **Tier-1 QuickJS-NG (`-no_tier1_js`, Δ = `-17.1` pts)**: Disabling JS drops Peak RSS to **7.03 MB** and boosts raw throughput on static pages, but fails all dynamic SPAs & WebMCP (`T08`–`T11`, plus all 10 SPA pages in `T14`), proving QuickJS-NG is indispensable for modern dynamic sites.
2. **Min-Style 7-Property External CSS (`-no_minstyle_css`, Δ = `-5.4` pts)**: Skipping external CSS causes hidden prompt-injection leakage to jump from **0.0% → 33.3%** (`T04`) and fails **30/50** CSS-filtered batch pages (`T14`), proving external stylesheet evaluation is essential even without a layout engine.
3. **17 KB Quantized GBDT Reader (`-no_gbdt_reader`, Δ = `-12.2` pts)**: Without RFC-0006 salience filtering, `T01` token compression collapses from **24.0× → 3.7×** and boilerplate leakage jumps from **0% → 80%** — proving 17 KB of quantized integer trees delivers an order-of-magnitude LLM token win.
4. **Tier-0 Lazy Fast-Path (`-no_tier0_fastpath`, Δ = `-6.2` pts)**: Forcing QuickJS-NG to boot unconditionally on every static/form page reduces 50-page throughput from **53.6 → 14.4 pages/s** and increases median task latency from **8.85 → 69.44 ms**.
5. **CJK Legacy Decoders (`-no_cjk_encodings`, Δ = `-5.3` pts)**: Turning off `WEBR_ENABLE_CJK_ENCODINGS` trims **236 KB** from the stripped ELF (`2.040 → 1.810 MiB`), but drops GB18030 Chinese article recall (`T02`) from **100% → 0%**. Keeping CJK decoders ON by default is well worth ~230 KB.
6. **Default SSRF IP Pinning (`-no_ssrf_guard`, Δ = `-4.7` pts)**: Turning off default private-IP blocking saves 0 ms and 0 KB while exposing cloud metadata (`169.254.169.254`) and loopback services (`T12`).
