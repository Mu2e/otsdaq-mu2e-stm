# Bundled JavaScript libraries

Local copies so the STM DQM pages work without internet access and do not
change when a CDN publishes a new release. Byte-identical to the CDN files the
pages used before (fetched 2026-12-07).

| File | Library | Licence | Was loaded from |
|---|---|---|---|
| lucide-1.88.0.min.js | Lucide icons 1.88.0 (UMD) | ISC | https://unpkg.com/lucide@latest |
| chart-4.6.3.umd.min.js | Chart.js 4.6.3 | MIT | https://cdn.jsdelivr.net/npm/chart.js |
| chart-4.4.1.umd.min.js | Chart.js 4.4.1 | MIT | https://cdn.jsdelivr.net/npm/chart.js@4.4.1 |
| chartjs-plugin-annotation-1.4.0.min.js | chartjs-plugin-annotation 1.4.0 | MIT | https://cdn.jsdelivr.net/npm/chartjs-plugin-annotation@1.4.0 |
| chartjs-plugin-annotation-3.0.1.min.js | chartjs-plugin-annotation 3.0.1 | MIT | https://cdn.jsdelivr.net/npm/chartjs-plugin-annotation@3.0.1 |
| hammer-2.0.8.min.js | Hammer.js 2.0.8 (header says 2.0.7, a known quirk of that release); needed for panning | MIT | https://cdn.jsdelivr.net/npm/hammerjs@2.0.8 (added 2026-12-07) |
| chartjs-plugin-zoom-2.2.0.min.js | chartjs-plugin-zoom 2.2.0 (Spectrum / Normalization zoom and pan) | MIT | https://cdn.jsdelivr.net/npm/chartjs-plugin-zoom@2.2.0 (added 2026-12-07) |

To upgrade, download the new file, add it here and change the `<script src>`
in the pages that use it.
