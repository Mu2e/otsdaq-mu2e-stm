// ===== Stay on the current page across a refresh =====
// The STM pages run in an ots desktop window that always opens STMMain.html,
// so refreshing the browser would land back on the main page. Every page
// records itself for this browser tab (sessionStorage), and STMMain.html
// returns to that page when it is (re)opened, unless the user got there from
// another STM page (Home / back buttons), in which case the main page stays.
// A new tab or browser session starts on the main page as before.
const STM_LAST_PAGE_KEY = "stmLastPage";

function isStmPageUrl(url) {
    try {
        const u = new URL(url, window.location.href);
        return u.origin === window.location.origin && /\/STM[A-Za-z]*\.html$/.test(u.pathname);
    } catch {
        return false;
    }
}

// Record the page as it is now (path + query), e.g. after a page changes its
// URL parameters with window.history.replaceState.
function rememberCurrentPage() {
    try {
        sessionStorage.setItem(STM_LAST_PAGE_KEY, window.location.pathname + window.location.search);
    } catch {
        // storage unavailable
    }
}

(function restoreOrRememberPage() {
    const here = window.location.pathname + window.location.search;
    let last = null;
    try {
        last = sessionStorage.getItem(STM_LAST_PAGE_KEY);
    } catch {
        return;  // storage unavailable: just stay where we are
    }

    const onMain = /\/STMMain\.html$/.test(window.location.pathname);
    if (onMain && last && last !== here && !isStmPageUrl(document.referrer)) {
        window.location.replace(last);
        return;
    }
    sessionStorage.setItem(STM_LAST_PAGE_KEY, here);
})();

// ===== Query param forwarding =====
document.addEventListener("DQMContentLoaded", () => {
    const params = window.location.search;

    if (params) {
        document.querySelectorAll("a").forEach(link => {
            link.href += params;
        });
    }
});

// ===== GLOBAL THRESHOLDS =====
// The alarm limits themselves come from the producer (data.config, see
// dqmConfig); these only set the page colouring below an alarm.
const DQM_THRESHOLDS = {

    rate: {
        min: 1,                    // Hz: below this the flow card is bad
        warn_fraction: 0.99        // warn below this fraction of the nominal EWT rate
    },

    timing: {
        lost_warn_fraction: 0.1,   // warn when missing windows exceed 10% of the alarm limit
        drift_warn_fraction: 0.5   // warn above half of the drift alarm limit
    },

    beam: {
        // Beam-line centroid shift, as a fraction of the producer's
        // calibration tolerance (3 sigma incl. bin width): warn above this.
        shift_warn_fraction: 0.5
    }

};

// Producer configuration written with every status (STMDQMJsonProducer FCL),
// with the module defaults for older files that do not carry it.
function dqmConfig(data) {
    const c = data?.config || {};
    const num = (v, d) => (Number.isFinite(Number(v)) ? Number(v) : d);
    return {
        statusInterval: num(c.status_interval_s, 0.5),
        adcSamplesPerEWT: num(c.adc_samples_per_ewt, 30000),
        rawLengthTolerance: num(c.raw_length_tolerance, 8),
        adcClockTicksPerEWT: num(c.adc_clock_ticks_per_ewt, 7500),
        dtcTicksPerEWT: num(c.dtc_ticks_per_ewt, 4000),
        eventWindowUs: num(c.event_window_us, 100),
        dtcTolerance: num(c.dtc_tolerance, 1),
        adcTolerance: num(c.adc_tolerance, 2),
        maxLostFraction: num(c.max_lost_fraction, 1e-3),
        maxClockDriftPpm: num(c.max_clock_drift_ppm, 10),
        minPulseRate: num(c.min_pulse_rate_hz, 1),
        maxPulseRate: num(c.max_pulse_rate_hz, 1e6)
    };
}

// Card states for the live metrics of one status interval, consistent with the
// producer's alarms (an alarm condition is "bad" or "warn" as in
// getAlarmSeverity; values short of an alarm can still be "warn").
function dqmStates(data) {
    const cfg = dqmConfig(data);
    const w = data?.window || {}, t = data?.timing || {}, i = data?.integrity || {}, d = data?.detector || {};
    const events = Number(w.events) || 0;
    const rate = Number(w.event_rate_hz) || (events / (Number(w.seconds) || cfg.statusInterval));
    const nominalRate = 1e6 / cfg.eventWindowUs;
    const lost = Number(w.lost_fraction) || 0;
    const drift = Math.abs(Number(t.clock_drift_ppm) || 0);
    const count = v => Number(v) || 0;
    return {
        flow: rate < DQM_THRESHOLDS.rate.min ? "bad"
            : rate < DQM_THRESHOLDS.rate.warn_fraction * nominalRate ? "warn" : "ok",
        // ewt_gap_error and clock_drift_error are warnings; colour from a fraction of their limit.
        lost: lost > DQM_THRESHOLDS.timing.lost_warn_fraction * cfg.maxLostFraction ? "warn" : "ok",
        order: count(t.ewt_duplicates) + count(t.ewt_backwards) > 0 ? "bad" : "ok",
        dtc: count(t.dtc_mismatches) > 0 ? "bad" : "ok",
        adc: count(t.adc_mismatches) > 0 ? "bad" : "ok",
        drift: drift > DQM_THRESHOLDS.timing.drift_warn_fraction * cfg.maxClockDriftPpm ? "warn" : "ok",
        header: count(i.header_errors) > 0 ? "bad" : "ok",
        flags: count(i.bad_data_flags) + count(i.missing_flags) > 0 ? "warn" : "ok",
        rawLength: count(i.raw_length_errors) > 0 ? "warn" : "ok",
        // The producer judges the pulse rate over pulse_rate_window_s of live time,
        // not per status interval (a low-rate detector often has no pulse in one).
        pulse: data?.alarms?.pulse_rate_error ? "warn" : "ok",
        stale: data?.stale ? "bad" : "ok"
    };
}

// Worst of several card states.
function worstState(...states) {
    if (states.includes("bad")) return "bad";
    if (states.includes("warn")) return "warn";
    return "ok";
}

// Alarms of STMDQMJsonProducer, grouped by page.
const DQM_ALARMS = {
    timing: ["ewt_order_error", "ewt_gap_error", "transition_error"],
    clocks: ["dtc_clock_error", "adc_clock_error", "clock_drift_error"],
    integrity: ["header_error", "data_flag_error", "raw_length_error", "pulse_rate_error"]
};

// ===== Data status (GLOBAL) =====
function getDataAgeSeconds(data) {
    if (!data || !data.timestamp) return Infinity;
    return Date.now() / 1000 - data.timestamp;
}

// No new data: the status file's timestamp has not changed for DATA_STALE_SEC
// seconds, timed on this browser's clock so the clocks of the DQM machine and
// this computer need not agree. The producer writes every 0.5 s. A file that
// is already very old when the page opens (DATA_OLD_SEC, by the timestamp) is
// flagged at once rather than after DATA_STALE_SEC.
const DATA_STALE_SEC = 15;
const DATA_OLD_SEC = 300;
const lastDataChange = {};  // stream key -> { timestamp, seenAt (ms) }

function dataStreamKey(data) {
    return String(data?.detector ?? data?.channel ?? getDetector());
}

// Seconds since this stream's status file last changed (0 when it just did).
function secondsSinceNewData(data) {
    const key = dataStreamKey(data);
    const ts = data?.timestamp ?? null;
    const now = Date.now();
    const rec = lastDataChange[key];

    if (!rec || rec.timestamp !== ts) {
        const age = ts ? now / 1000 - ts : Infinity;
        // First sight of an already old file: count it as old from the start.
        const seenAt = !rec && age > DATA_OLD_SEC ? now - age * 1000 : now;
        lastDataChange[key] = { timestamp: ts, seenAt };
        return (now - seenAt) / 1000;
    }
    return (now - rec.seenAt) / 1000;
}

function isSystemStopped(data) {
    if (!data || !data.timestamp) return true;
    return secondsSinceNewData(data) > DATA_STALE_SEC;
}

// "45 s", "12 min", "3 h"
function formatDuration(sec) {
    if (!Number.isFinite(sec)) return "a long time";
    if (sec < 120) return `${Math.round(sec)} s`;
    if (sec < 7200) return `${Math.round(sec / 60)} min`;
    return `${Math.round(sec / 3600)} h`;
}

function noNewDataText(data) {
    const last = data?.timestamp
        ? ` | last data ${new Date(data.timestamp * 1000).toLocaleTimeString()}`
        : "";
    return `NO NEW DATA for ${formatDuration(secondsSinceNewData(data))}${last}`;
}

// ===== DQM output format =====
// Status JSON layout these pages are written for; must match
// kStatusSchemaVersion in OTSDQM/STMDQMJsonProducer_module.cc. Older producer
// output has no schema_version (= 1).
const STM_DQM_SCHEMA_VERSION = 3;

function isDqmOutdated(data) {
    return !!data && (Number(data.schema_version) || 1) < STM_DQM_SCHEMA_VERSION;
}

const DQM_OUTDATED_TEXT = "DQM OUT OF DATE: some values are missing, ask an expert to rebuild/restart the STM DQM";

function getSystemState(data) {
    if (!data) return "unknown";
    if (isSystemStopped(data)) return "stopped";
    if (isDqmOutdated(data)) return "outdated";
    if (getActiveAlarms(data).length > 0) return "alarm";
    return "ok";
}

// ===== Line set (from the STMSpectrumProducer snapshot) =====
// The producer's fcl parameter `mode` picks the lines it fits. It writes them in
// slot order: two normalization lines and one check-only line
// (contributes_to_nmu false).
//   BEAM:   347 keV, 844 keV (check), 1809 keV
//   SOURCE: Cs-137 662 keV, Co-60 1332 keV (check), Eu-152 344 keV
//   BACKGROUND (per detector, calibration monitor only, nothing contributes to N):
//     HPGe 207mPb 570 keV, 511 keV (check), 207mPb 1064 keV
//     LaBr Pb-214 352 keV, 511 keV (check), Bi-214 609 keV
// Newer producers mark each slot with role "main" / "check"; older ones only
// with contributes_to_nmu, which is the same in BEAM and SOURCE.
// Each entry: name, energy (exactly as in the JSON, so lookups by energy match),
// contributes, label ("347 keV", "Cs-137 662 keV") and key (integer keV, the
// suffix of the producer's per-line JSON keys such as yield_347, validation_844).
const STM_BEAM_LINES = [
    { name: "Mu2e_347", energy: 347, contributes: true },
    { name: "Mu2e_844", energy: 844, contributes: false },
    { name: "Mu2e_1809", energy: 1809, contributes: true }
];

function stmLineLabel(name, energy) {
    const keV = Math.round(Number(energy)) + " keV";
    const parts = String(name ?? "").split("_");
    if (parts.length < 2 || parts[0] === "Mu2e") return keV;
    return parts[0].replace(/^([A-Za-z]+)(\d+)(m?)$/, "$1-$2$3") + " " + keV;
}

// Main (non-check) slot of a JSON line, see above.
function stmIsMainLine(line) {
    return line?.role ? line.role === "main" : !!line?.contributes_to_nmu;
}

// SOURCE and BACKGROUND report the integral (net) counts of the main lines;
// only BEAM reports N_mu. BACKGROUND has no normalization at all.
function stmReportsIntegrals(mode) { return mode === "SOURCE" || mode === "BACKGROUND"; }

// Snapshots written before the mode existed have no `mode`: they are BEAM.
function stmLineSet(snapshot) {
    const raw = snapshot?.normalization?.run?.lines;
    const lines = (Array.isArray(raw) && raw.length > 0)
        ? raw.map(l => ({ name: l.name, energy: Number(l.energy_keV), contributes: stmIsMainLine(l) }))
        : STM_BEAM_LINES;
    const all = lines.map(l => ({ ...l, label: stmLineLabel(l.name, l.energy), key: String(Math.round(l.energy)) }));
    return {
        mode: snapshot?.mode ?? snapshot?.normalization?.mode ?? "BEAM",
        lines: all,
        norm: all.filter(l => l.contributes),
        check: all.find(l => !l.contributes) ?? null
    };
}

// Reported normalization quantity of a mode: stopped muons (BEAM) or the
// integral counts of the normalization lines (SOURCE).
function stmNormSymbolHtml(mode) { return stmReportsIntegrals(mode) ? "integral counts" : "N<sub>μ</sub>"; }
function stmNormSymbolText(mode) { return stmReportsIntegrals(mode) ? "integral counts" : "Nμ"; }

// Integer counts with thousands separators, "--" when missing.
function stmFormatCounts(v) { return v === null || v === undefined ? "--" : Math.round(v).toLocaleString(); }

// SOURCE mode reports the integral (net) counts of the two normalization lines
// instead of the corrected N; the corrected values stay in the JSON for reference.
// norm: a normalization.run or .subrun block. Returns [{label, net, error}] in
// slot order, net/error null when missing.
function stmLineIntegrals(norm, lineSet) {
    const lines = Array.isArray(norm?.lines) ? norm.lines : [];
    return lineSet.norm.map(l => {
        const line = lines.find(x => Number(x.energy_keV) === l.energy);
        const net = Number(line?.net), error = Number(line?.net_error);
        return { label: l.label, net: Number.isFinite(net) ? net : null,
                 error: Number.isFinite(error) ? error : null };
    });
}

// Relabel the static parts of a page for the producer's mode:
//   .stm-nsym       -> Nμ / N_decays
//   .stm-mode-word  -> Beam / Source
function stmApplyModeLabels(mode) {
    document.querySelectorAll(".stm-nsym").forEach(el => { el.innerHTML = stmNormSymbolHtml(mode); });
    document.querySelectorAll(".stm-mode-word").forEach(el => {
        el.textContent = mode === "SOURCE" ? "Source" : mode === "BACKGROUND" ? "Background" : "Beam";
    });
}

// ===== Beam health (from the STMSpectrumProducer snapshot) =====
// Calibration status, centroid shifts of the two normalization lines (347/1809
// keV in BEAM, 662/344 keV in SOURCE) and run N_mu, for the Overview and Trends
// pages. Takes the snapshot from getLatestNormalizationSnapshot(); returns null
// without one.
function getBeamHealth(snapshot) {
    if (!snapshot) return null;
    const norm = snapshot.normalization ?? {};
    const lineSet = stmLineSet(snapshot);
    const spec = snapshot.spectrum?.run ?? {};
    const cal = stmCalibration(spec);
    const binWidth = Number(spec.adc_per_bin) || 1;

    // Shift of a measured line from its expected energy, in keV. The state
    // uses the same tolerance as the producer's calibration check.
    const shift = energy => {
        const peak = (spec.peaks ?? []).find(p => Number(p.energy) === energy);
        if (!peak || !peak.found || !cal) return { value: null, tolerance: null, state: "warn" };
        const value = cal.a * Number(peak.mean) + cal.b - energy;
        const sigmaKeV = stmFwhmKeV(spec, energy) / 2.354820045;
        const binKeV = Math.abs(cal.a) * binWidth;
        const tolerance = 3 * Math.sqrt(sigmaKeV * sigmaKeV + binKeV * binKeV / 12);
        const size = Math.abs(value);
        const state = size > tolerance ? "bad"
                    : size > DQM_THRESHOLDS.beam.shift_warn_fraction * tolerance ? "warn" : "ok";
        return { value, tolerance, state };
    };

    const calibrationStatus = norm.calibration_status ?? null;
    const run = norm.run ?? {};
    const nmu = Number(run.nmu);
    const nmuError = Number(run.nmu_error);

    let nmuState = "warn";
    if (run.status === "SUCCESS") nmuState = "ok";
    else if (run.status === "CALIBRATION_INVALID" || run.status === "FIT_FAILED") nmuState = "bad";

    return {
        run: snapshot.run,
        subrun: snapshot.subrun,
        calibrationStatus,
        calibrationState: calibrationStatus === "source_validated" ? "ok"
                        : calibrationStatus === "source_mismatch" ? "bad" : "warn",
        mode: lineSet.mode,
        // shiftNorm1/2: centroid shifts of the normalization lines, labelled by normLabels.
        normLabels: lineSet.norm.map(l => l.label),
        shiftNorm1: shift(lineSet.norm[0]?.energy),
        shiftNorm2: shift(lineSet.norm[1]?.energy),
        // SOURCE: run integral counts of the normalization lines (what the pages show)
        integrals: stmLineIntegrals(run, lineSet),
        nmu: Number.isFinite(nmu) && run.normalization_valid ? nmu : null,
        nmuError: Number.isFinite(nmuError) ? nmuError : null,
        nmuStatus: run.status ?? null,
        nmuState
    };
}

// ===== Threshold helper =====
function getState(val, warn, bad) {
    if (val >= bad) return "bad";
    if (val >= warn) return "warn";
    return "ok";
}

// ===== Alarm severity =====
// bad: the data itself is wrong (corrupt headers, clocks inconsistent with the
// EWT, repeated or backwards EWTs). warn: data lost or flagged, or a rate/drift
// outside its limits.
function getAlarmSeverity(alarm) {

    switch (alarm) {
        case "header_error":
        case "ewt_order_error":
        case "dtc_clock_error":
        case "adc_clock_error":
            return "bad";

        case "ewt_gap_error":
        case "clock_drift_error":
        case "data_flag_error":
        case "raw_length_error":
        case "pulse_rate_error":
        case "transition_error":
            return "warn";

        case "cleared":
            return "ok";
    }

    // Logs written by older producer versions
    if (alarm.includes("clock") || alarm.includes("correlation")) return "bad";
    if (alarm.includes("ewt") || alarm.includes("transition")) return "warn";

    return "ok";
}

// ===== Detector detection =====
function getDetector() {
    if (window.location.pathname.toLowerCase().includes("labr")) return "labr";
    return "hpge";
}

// ===== JSON path (auto depth-safe) =====
function getJSONPath(detector) {
    const path = window.location.pathname.toLowerCase();

    if (path.includes("/hpge/") || path.includes("/labr/")) {
        return `../../json/stm_${detector}.json`;
    }

    return `../json/stm_${detector}.json`;
}

// ===== Fetch JSON (cache-safe) =====
async function fetchSTM(detector = getDetector()) {
    const path = getJSONPath(detector);
    const res = await fetch(path + "?_=" + Date.now(), { cache: "no-store" });
    // Without this check an HTTP error page surfaces as a confusing JSON parse error.
    if (!res.ok) {
        throw new Error(`DQM JSON unavailable (HTTP ${res.status}): ${path}`);
    }
    return await res.json();
}

// ===== Normalization snapshots (STMSpectrumProducer) =====
// The producer writes, under its jsonBasePath (served as <base>/json/):
//   normalization/<detector>/latest.json              {run, subrun, file}
//   normalization/<detector>/run_<R>/subrun_NNNN.json  full snapshot
// Each snapshot holds spectrum.{run,subrun} (histogram, fit, residuals, FFT)
// and normalization.{run,subrun}. Used by STMSpectra.html and STMNorm.html.
function getNormalizationDir(detector = getDetector()) {
    return getBasePath() + "json/normalization/" + detector + "/";
}

// Per-bin arrays (histogram, residuals, fft_power) of mostly-zero spectra are
// written sparse: {n, segments:[[first, [values...]], ...]}. Expand them back
// to plain arrays; plain arrays (older producers, simulators) pass through.
function stmExpandBins(x) {
    if (Array.isArray(x) || !x || typeof x !== "object" || !Number.isInteger(x.n)) return x;
    const out = new Array(x.n).fill(0);
    for (const [first, values] of x.segments ?? []) {
        values.forEach((v, k) => { if (first + k < x.n) out[first + k] = v; });
    }
    return out;
}

function stmExpandSnapshot(snapshot) {
    for (const which of ["run", "subrun"]) {
        const spec = snapshot?.spectrum?.[which];
        if (!spec) continue;
        for (const key of ["histogram", "residuals", "fft_power"]) {
            if (key in spec) spec[key] = stmExpandBins(spec[key]);
        }
        const base = snapshot?.baseline?.[which];
        for (const key of ["samples_hist", "diffs_hist"]) {
            if (base?.[key]) base[key].counts = stmExpandBins(base[key].counts);
        }
    }
    return snapshot;
}

async function fetchJSONNoCache(url) {
    const res = await fetch(url + "?_=" + Date.now(), { cache: "no-store" });
    if (!res.ok) {
        throw new Error(`HTTP ${res.status}: ${url}`);
    }
    return await res.json();
}

// Returns {key, snapshot} when a new completed subrun is available, or null if
// latest.json still points at lastKey. Only the tiny pointer file is fetched
// on every poll; the full snapshot only when it changes.
async function fetchNormalizationSnapshot(lastKey = null, detector = getDetector()) {
    const dir = getNormalizationDir(detector);
    const pointer = await fetchJSONNoCache(dir + "latest.json");
    if (!pointer || typeof pointer.file !== "string" || /(^|\/)\.\.(\/|$)/.test(pointer.file)) {
        throw new Error("latest.json has no valid 'file' entry");
    }
    const key = `${pointer.run}:${pointer.subrun}`;
    if (key === lastKey) return null;

    const snapshot = await fetchJSONNoCache(dir + pointer.file);
    if (!snapshot || typeof snapshot !== "object" || !snapshot.spectrum || !snapshot.normalization) {
        throw new Error(`snapshot ${pointer.file} is missing spectrum/normalization`);
    }
    return { key, snapshot: stmExpandSnapshot(snapshot) };
}

// Latest snapshot, cached: pages polling every second only re-download the
// full snapshot when a new subrun has completed.
let normalizationCache = { key: null, snapshot: null };

async function getLatestNormalizationSnapshot(detector = getDetector()) {
    const update = await fetchNormalizationSnapshot(normalizationCache.key, detector);
    if (update) normalizationCache = update;
    return normalizationCache.snapshot;
}

// ===== Earlier snapshots (run / subrun pickers) =====
// STMSpectrumProducer also writes, next to latest.json:
//   normalization/<detector>/index.json                 {runs:[{run, subruns:[...]}]}, newest run first
//   normalization/<detector>/run_<R>/history.jsonl      one line per subrun: subrun, timestamp,
//                                                       mode, run nmu/nmu_error, lines (net counts,
//                                                       found, shift_keV, shift_tolerance_keV)
// and STMDQMJsonProducer writes trends/stm_trend_<detector>.json (Trends page).
// Older producers write neither: the pages then offer only the latest
// snapshot and build the history while open, as before.
function snapshotFile(run, subrun) {
    return `run_${run}/subrun_${String(subrun).padStart(4, "0")}.json`;
}

async function fetchSnapshotIndex(detector = getDetector()) {
    try {
        const index = await fetchJSONNoCache(getNormalizationDir(detector) + "index.json");
        if (!Array.isArray(index?.runs)) return null;
        return index.runs
            .map(r => ({ run: Number(r.run), subruns: (r.subruns || []).map(Number).filter(Number.isFinite) }))
            .filter(r => Number.isFinite(r.run) && r.subruns.length > 0);
    } catch {
        return null;
    }
}

async function fetchSnapshot(run, subrun, detector = getDetector()) {
    const file = snapshotFile(run, subrun);
    const snapshot = await fetchJSONNoCache(getNormalizationDir(detector) + file);
    if (!snapshot || typeof snapshot !== "object" || !snapshot.spectrum || !snapshot.normalization) {
        throw new Error(`snapshot ${file} is missing spectrum/normalization`);
    }
    return stmExpandSnapshot(snapshot);
}

// Entries of run_<R>/history.jsonl, one per subrun (the last line wins when a
// subrun was written twice), ascending; null when the file does not exist.
async function fetchRunHistory(run, detector = getDetector()) {
    const url = getNormalizationDir(detector) + `run_${run}/history.jsonl`;
    const res = await fetch(url + "?_=" + Date.now(), { cache: "no-store" });
    if (!res.ok) return null;
    const bySubrun = new Map();
    for (const line of (await res.text()).split("\n")) {
        if (!line.trim()) continue;
        try {
            const entry = JSON.parse(line);
            if (Number.isFinite(Number(entry.subrun))) bySubrun.set(Number(entry.subrun), entry);
        } catch {
            // a partly written last line: skip it
        }
    }
    return [...bySubrun.values()].sort((a, b) => a.subrun - b.subrun);
}

// Run / subrun picker shared by the Spectrum and Normalization pages.
// Markup: <select id="pickRun">, <select id="pickSubrun">, <button id="pickLatest">.
// The choice is kept in the page address (?run=R&subrun=S) so a link opens the
// same snapshot; no parameters = follow the latest snapshot live.
const snapshotPicker = {
    index: null,
    run: null,        // null = live (latest)
    subrun: null,
    onChange: null,

    isLive() { return this.run === null; },

    async init(onChange) {
        this.onChange = onChange;
        const params = new URLSearchParams(window.location.search);
        const run = Number(params.get("run")), subrun = Number(params.get("subrun"));
        if (params.get("run") !== null && Number.isFinite(run)) {
            this.run = run;
            this.subrun = params.get("subrun") !== null && Number.isFinite(subrun) ? subrun : null;
        }
        document.getElementById("pickRun").addEventListener("change", e => {
            const v = e.target.value;
            if (v === "") { this.select(null, null); return; }
            const entry = this.index?.find(r => r.run === Number(v));
            this.select(Number(v), entry ? entry.subruns[entry.subruns.length - 1] : null);
        });
        document.getElementById("pickSubrun").addEventListener("change", e => {
            if (this.run !== null) this.select(this.run, Number(e.target.value));
        });
        document.getElementById("pickLatest").addEventListener("click", () => this.select(null, null));
        await this.refreshIndex();
    },

    async refreshIndex() {
        const index = await fetchSnapshotIndex();
        if (index) this.index = index;
        // A run from the URL without a subrun: take its last subrun.
        if (this.run !== null && this.subrun === null) {
            const entry = this.index?.find(r => r.run === this.run);
            if (entry) this.subrun = entry.subruns[entry.subruns.length - 1];
        }
        this.render();
    },

    select(run, subrun) {
        this.run = run;
        this.subrun = run === null ? null : subrun;
        const params = new URLSearchParams();
        if (this.run !== null) {
            params.set("run", this.run);
            if (this.subrun !== null) params.set("subrun", this.subrun);
        }
        const qs = params.toString();
        window.history.replaceState(null, "", window.location.pathname + (qs ? `?${qs}` : ""));
        rememberCurrentPage();
        this.render();
        if (this.onChange) this.onChange();
    },

    render() {
        const runSel = document.getElementById("pickRun");
        const subSel = document.getElementById("pickSubrun");
        const runs = this.index || [];

        const runOptions = [`<option value="">Latest (live)</option>`]
            .concat(runs.map(r => `<option value="${r.run}">${r.run}</option>`));
        if (this.run !== null && !runs.some(r => r.run === this.run)) {
            runOptions.push(`<option value="${this.run}">${this.run}</option>`);
        }
        const runKey = runOptions.join("");
        if (runSel.dataset.key !== runKey) { runSel.innerHTML = runKey; runSel.dataset.key = runKey; }
        runSel.value = this.run === null ? "" : String(this.run);

        const entry = runs.find(r => r.run === this.run);
        const subruns = entry ? [...entry.subruns].reverse() : (this.subrun !== null ? [this.subrun] : []);
        const subKey = subruns.map(s => `<option value="${s}">${s}</option>`).join("");
        if (subSel.dataset.key !== subKey) { subSel.innerHTML = subKey; subSel.dataset.key = subKey; }
        subSel.disabled = this.run === null;
        if (this.subrun !== null) subSel.value = String(this.subrun);

        document.getElementById("pickLatest").disabled = this.run === null;
    }
};

// ===== Remembered page settings (this browser) =====
function getStmSetting(key, fallback) {
    try {
        const v = localStorage.getItem("stm." + key);
        return v === null ? fallback : JSON.parse(v);
    } catch {
        return fallback;
    }
}

function setStmSetting(key, value) {
    try { localStorage.setItem("stm." + key, JSON.stringify(value)); } catch { /* storage unavailable */ }
}

// Log/linear y axis of a chart, remembered under `key`; returns the new state.
function setChartLogY(chart, key, log) {
    chart.options.scales.y.type = log ? "logarithmic" : "linear";
    chart.update("none");
    setStmSetting("log." + key, log);
    return log;
}

function toggleChartLogY(chart, key) {
    return setChartLogY(chart, key, chart.options.scales.y.type !== "logarithmic");
}

// ===== Zoom and pan (chartjs-plugin-zoom) =====
// Drag to zoom the x axis, Shift+drag to pan, Ctrl+wheel to zoom, double-click
// to reset. Plain wheel scrolling keeps scrolling the page.
const STM_ZOOM_HINT = "Drag to zoom · Shift+drag to pan · Ctrl+wheel to zoom · double-click to reset";

function stmZoomOptions() {
    return {
        limits: { x: { min: "original", max: "original" } },
        pan: { enabled: true, mode: "x", modifierKey: "shift" },
        zoom: {
            mode: "x",
            drag: { enabled: true, backgroundColor: "rgba(0,229,255,0.15)", borderColor: "#00e5ff", borderWidth: 1 },
            wheel: { enabled: true, modifierKey: "ctrl" },
            pinch: { enabled: true }
        }
    };
}

function enableChartZoom(chart) {
    if (!window.ChartZoom && !Chart.registry?.plugins?.get?.("zoom")) return;
    chart.options.plugins.zoom = stmZoomOptions();
    chart.canvas.addEventListener("dblclick", () => chart.resetZoom?.());
    chart.update("none");
}

// Set the x range for new data, unless the user has zoomed or panned.
function setChartXRange(chart, min, max) {
    const zoom = chart.options.plugins?.zoom;
    if (zoom?.limits) zoom.limits.x = { min, max };
    if (chart.isZoomedOrPanned?.()) return;
    chart.options.scales.x.min = min;
    chart.options.scales.x.max = max;
}

// ===== Save / copy =====
function downloadBlob(filename, blob) {
    const link = document.createElement("a");
    link.href = URL.createObjectURL(blob);
    link.download = filename;
    document.body.appendChild(link);
    link.click();
    link.remove();
    setTimeout(() => URL.revokeObjectURL(link.href), 1000);
}

function csvCellValue(v) {
    const s = String(v ?? "");
    return /[",\n]/.test(s) ? `"${s.replace(/"/g, '""')}"` : s;
}

function downloadCsvRows(filename, header, rows) {
    const csv = [header, ...rows].map(r => r.map(csvCellValue).join(",")).join("\n") + "\n";
    downloadBlob(filename, new Blob([csv], { type: "text/csv" }));
}

// PNG of a chart, or several charts stacked top to bottom, on the page's card
// background (the canvases themselves are transparent).
function downloadChartPng(charts, filename) {
    const list = (Array.isArray(charts) ? charts : [charts]).filter(Boolean);
    if (!list.length) return;
    const out = document.createElement("canvas");
    out.width = Math.max(...list.map(c => c.canvas.width));
    out.height = list.reduce((h, c) => h + c.canvas.height, 0);
    const ctx = out.getContext("2d");
    ctx.fillStyle = getComputedStyle(list[0].canvas.closest(".card") || document.body).backgroundColor || "#1c1c1c";
    ctx.fillRect(0, 0, out.width, out.height);
    let y = 0;
    for (const c of list) { ctx.drawImage(c.canvas, 0, y); y += c.canvas.height; }
    out.toBlob(blob => blob && downloadBlob(filename, blob), "image/png");
}

// Copy text; works on plain http too (the clipboard API needs https or localhost).
async function copyText(text) {
    try {
        if (navigator.clipboard && window.isSecureContext) {
            await navigator.clipboard.writeText(text);
            return true;
        }
    } catch {
        // fall back below
    }
    const area = document.createElement("textarea");
    area.value = text;
    area.style.cssText = "position:fixed; top:-1000px; opacity:0;";
    document.body.appendChild(area);
    area.select();
    let ok = false;
    try { ok = document.execCommand("copy"); } catch { ok = false; }
    area.remove();
    return ok;
}

// Briefly show the result on the button that was pressed.
function flashButton(button, text) {
    if (!button) return;
    const original = button.dataset.label || button.textContent;
    button.dataset.label = original;
    button.textContent = text;
    setTimeout(() => { button.textContent = original; }, 1500);
}

// ===== Old snapshot while the DQM is taking data =====
// The spectrum snapshots are written once per completed subrun. If the newest
// one is much older than the usual spacing between subruns while the live DQM
// status is still updating, the spectrum producer has probably stopped.
const SNAPSHOT_STALE_MIN_FLOOR = 10;   // never warn before this many minutes
const SNAPSHOT_STALE_DEFAULT_MIN = 30; // when the subrun spacing is unknown

// Typical minutes between subruns from history timestamps (median of the last 10 gaps).
function typicalSubrunMinutes(entries) {
    const ts = (entries || []).map(e => Number(e.timestamp)).filter(Number.isFinite).slice(-11);
    const gaps = [];
    for (let i = 1; i < ts.length; i++) if (ts[i] > ts[i - 1]) gaps.push((ts[i] - ts[i - 1]) / 60);
    if (gaps.length < 2) return null;
    gaps.sort((a, b) => a - b);
    return gaps[Math.floor(gaps.length / 2)];
}

// Warning text, or "" when all is well (or nothing to compare with).
function snapshotStaleWarning(snapshot, liveData, historyEntries) {
    if (!snapshot || !liveData || isSystemStopped(liveData)) return "";
    const ts = Number(snapshot.timestamp);
    if (!Number.isFinite(ts)) return "";
    const ageMin = (Date.now() / 1000 - ts) / 60;
    const typical = typicalSubrunMinutes(historyEntries);
    const limit = typical ? Math.max(SNAPSHOT_STALE_MIN_FLOOR, 3 * typical) : SNAPSHOT_STALE_DEFAULT_MIN;
    if (ageMin <= limit) return "";
    return `No new spectrum snapshot for ${formatDuration(ageMin * 60)} while the DQM is taking data ` +
           `(subruns usually ${typical ? "every ~" + formatDuration(typical * 60) : "complete sooner"}). ` +
           `The spectrum producer may have stopped.`;
}

function showSnapshotWarning(text) {
    const el = document.getElementById("snapshotWarning");
    if (!el) return;
    el.textContent = text;
    el.style.display = text ? "" : "none";
}

// erfc, Abramowitz & Stegun 7.1.26 (|error| < 1.5e-7, relative for x >= 0): enough for display.
function stmErfc(x) {
    const ax = Math.abs(x);
    const t = 1 / (1 + 0.3275911 * ax);
    const y = (((((1.061405429 * t - 1.453152027) * t) + 1.421413741) * t - 0.284496736) * t +
               0.254829592) * t * Math.exp(-ax * ax);
    return x < 0 ? 2 - y : y;
}

function stmErf(x) {
    return 1 - stmErfc(x);
}

// CDF at d = x - centroid of the low-energy tail component (Gaussian sigma
// convolved with a low-side exponential of slope tau), as the producer's tailCdf.
function stmTailCdf(d, sigma, tau) {
    const gauss = 0.5 * stmErfc(-d / (Math.SQRT2 * sigma));
    const v = d / sigma + sigma / tau;
    if (v > 8) {
        const v2 = v * v;
        return gauss + Math.exp(-0.5 * d * d / (sigma * sigma)) / (v * Math.sqrt(2 * Math.PI)) *
            (1 - 1 / v2 + 3 / (v2 * v2));
    }
    return gauss + Math.exp(d / tau + 0.5 * sigma * sigma / (tau * tau)) * 0.5 * stmErfc(v / Math.SQRT2);
}

// The producer's line shape in bin i: (1 - f) Gaussian + f low-energy tail of
// slope tailSlope sigmas (peak.tail_fraction, resolution.tail_slope_sigma).
function stmLineFraction(i, binWidth, mean, sigma, tailFraction, tailSlope) {
    const gauss = stmBinFraction(i, binWidth, mean, sigma);
    if (!(tailFraction > 0) || !(tailSlope > 0)) return gauss;
    const tau = tailSlope * sigma, lo = i * binWidth - mean;
    return (1 - tailFraction) * gauss +
        tailFraction * (stmTailCdf(lo + binWidth, sigma, tau) - stmTailCdf(lo, sigma, tau));
}

// Fraction of a unit-area Gaussian in histogram bin i (same as the producer).
function stmBinFraction(i, binWidth, mean, sigma) {
    const lo = i * binWidth, hi = lo + binWidth;
    const k = 1 / (Math.SQRT2 * sigma);
    return 0.5 * (stmErf((hi - mean) * k) - stmErf((lo - mean) * k));
}

// {a, b} if the snapshot spectrum carries a usable calibration, else null.
function stmCalibration(spectrum) {
    const cal = spectrum?.calibration || {};
    const a = Number(cal.a), b = Number(cal.b);
    return (Number.isFinite(a) && a !== 0 && Number.isFinite(b)) ? { a, b } : null;
}

// ===== Spectrum plot x range =====
// Spectrum plots run from where the data starts, rounded down to a hundred, to
// the end of the histogram (adc_max), rounded up to a hundred; in ADC, or in keV
// on the calibrated energy plot.

// ADC at the lower edge of the bin where the data starts: the bin holding the
// first 0.1% of the counts, so a few stray low-ADC counts do not pull the axis
// down to 0. -1 for an empty histogram.
function stmSpectrumStartADC(hist, adcPerBin, fraction = 0.001) {
    const total = hist.reduce((s, v) => s + (Number(v) || 0), 0);
    if (!(total > 0)) return -1;
    const target = Math.max(1, fraction * total);
    let sum = 0;
    for (let i = 0; i < hist.length; i++) {
        sum += Number(hist[i]) || 0;
        if (sum >= target) return i * adcPerBin;
    }
    return -1;
}

// Round down to a hundred, never below 0.
function floorToHundred(v) {
    return Number.isFinite(v) ? Math.max(0, Math.floor(v / 100) * 100) : 0;
}

// Round up to a hundred, never below 0.
function ceilToHundred(v) {
    return Number.isFinite(v) ? Math.max(0, Math.ceil(v / 100) * 100) : 0;
}

// FWHM [keV] of the producer's resolution model at energy E [keV].
function stmFwhmKeV(spectrum, energy) {
    const r = spectrum?.resolution || {};
    const noise = Number(r.noise_keV) || 0, stat = Number(r.stat_keV_sqrt) || 0, drift = Number(r.drift) || 0;
    const e = Math.max(0, energy);
    return Math.sqrt(noise * noise + stat * stat * e + (drift * e) * (drift * e));
}

// The producer's fitted model per bin: global background, replaced in each line's
// fit window by that line's background
//   max(1, global) * (p0 + p1 t + p2 t^2 + p3 t^3),  t = (adc - centre_adc) / half_width_adc
// (current producers fit p0 + p1 t, p2 = p3 = 0), plus the bin-integrated lines
// (Gaussian + optional low-energy tail).
function stmFitModel(spectrum) {
    const hist = spectrum?.histogram;
    const cal = stmCalibration(spectrum);
    if (!Array.isArray(hist) || !cal) return null;
    const w = Number(spectrum.adc_per_bin) || 1;
    const adcMax = Number(spectrum.adc_max) || hist.length * w;
    const bg = spectrum.background_fit || {};
    const c0 = Number(bg.constant) || 0;
    let model;
    // SOURCE mode: no global background. The model exists only inside each line's
    // fit window (linear background + peak); elsewhere it is null (not drawn).
    const windowsOnly = bg.model === "none";
    if (windowsOnly) {
        model = hist.map(() => null);
    } else if (bg.model === "bremsstrahlung") {
        // fill * (amplitude / (exp(b1*E) + b2) + constant), E in MeV, the shape
        // averaged (Simpson) over the filled ADC range of the bin: height 0 is
        // not histogrammed, heights >= adc_max are overflow.
        const amp = Number(bg.amplitude) || 0, b1 = Number(bg.b1_per_MeV) || 0, b2 = Number(bg.b2) || 0;
        const f = adc => 1 / (Math.exp(b1 * (cal.a * adc + cal.b) / 1000) + b2);
        model = hist.map((_, i) => {
            const lo = Math.max(1, i * w), hi = Math.min(adcMax, (i + 1) * w);
            const fill = Math.max(0, hi - lo) / w;
            const s = (f(lo) + 4 * f(0.5 * (lo + hi)) + f(hi)) / 6;
            return Math.max(0, fill * (amp * s + c0)) || 0;
        });
    } else {
        // Older snapshots: constant + exponential at the bin centre.
        const amp = Number(bg.exponential_amplitude) || 0;
        const tau = Math.max(1, Number(bg.tau_keV) || 1);
        model = hist.map((_, i) => {
            const e = cal.a * (i + 0.5) * w + cal.b;
            return Math.max(0, c0 + amp * Math.exp(-Math.max(0, e) / tau));
        });
    }
    const globalModel = model.slice();
    for (const p of (spectrum.peaks || [])) {
        const lb = p.local_background;
        if (!lb || !lb.valid) continue;
        const centre = Number(lb.centre_adc), half = Number(lb.half_width_adc);
        const c = [lb.p0, lb.p1, lb.p2, lb.p3].map(v => Number(v) || 0);
        if (!Number.isFinite(centre) || !(half > 0)) continue;
        const first = Math.max(0, Number(lb.first_bin)), last = Math.min(hist.length - 1, Number(lb.last_bin));
        for (let i = first; i <= last; i++) {
            const t = ((i + 0.5) * w - centre) / half;
            const g = Math.max(1, globalModel[i] ?? 0);
            model[i] = Math.max(0, g * (c[0] + t * (c[1] + t * (c[2] + t * c[3]))));
        }
    }
    const res = spectrum.resolution || {};
    const tailSlope = Number(res.tail_slope_sigma) || 0;
    for (const p of (spectrum.peaks || [])) {
        const mean = Number(p.mean), sigma = Number(p.sigma), area = Number(p.area);
        const tailFraction = Number(p.tail_fraction) || 0;  // per line: f0 + f1 * E
        if (!p.found || !(sigma > 0) || !(area > 0) || !Number.isFinite(mean)) continue;
        const reach = tailFraction > 0 && tailSlope > 0 ? 4 * tailSlope * sigma : 0;
        const first = Math.max(0, Math.floor((mean - 8 * sigma - reach) / w) - 1);
        const last = Math.min(hist.length - 1, Math.floor((mean + 8 * sigma) / w) + 1);
        for (let i = first; i <= last; i++) {
            if (windowsOnly && model[i] === null) continue;  // tails outside the window
            model[i] += area * stmLineFraction(i, w, mean, sigma, tailFraction, tailSlope);
        }
    }
    return model;
}

function escapeHtml(value) {
    return String(value ?? "").replace(/[&<>"']/g, c => ({
        "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;"
    })[c]);
}

// ===== Alarm helper =====
function getActiveAlarms(data) {
    return Object.entries(data.alarms || {})
        .filter(([_, v]) => v === true)
        .map(([k]) => k);
}

// Worst severity of the active alarms: "bad", "warn" or "ok". Only "bad" turns a
// status box red and sounds the alarm; warnings alone show amber.
function alarmLevel(data) {
    return worstState(...getActiveAlarms(data).map(getAlarmSeverity));
}

// ===== Card helper =====
function setCard(id, value, state="ok") {
    const el = document.getElementById(id);
    if (!el) return;

    const card = el.closest(".card");

    el.textContent = value;

    if (!card) return;

    card.classList.remove("ok", "warn", "bad");
    card.classList.add(state);
}

// Small explanatory line under a card value (element with class "sub").
function setCardSub(id, text) {
    const el = document.getElementById(id);
    if (el) el.textContent = text;
}

// ===== Binary state helper =====
function stateBinary(val) {
    return val > 0 ? "bad" : "ok";
}

// ===== Run Tracking =====
function getRun() {
    return localStorage.getItem("currentRun");
}

function setRun(run) {
    localStorage.setItem("currentRun", run);
}

function checkRunChange(newRun) {
    const oldRun = getRun();

    if (oldRun === null) {
        setRun(newRun);
        return false;
    }

    if (String(oldRun) !== String(newRun)) {
        localStorage.setItem("previousRun", oldRun);
        setRun(newRun);
        return true;
    }

    return false;
}

function getBasePath() {
    const path = window.location.pathname.toLowerCase();

    if (path.includes("/hpge/") || path.includes("/labr/")) {
        return "../../";
    }

    return "../";
}

// ===== Alarm audio =====
const alarmAudio = new Audio(getBasePath() + "audio/alarm.mp3");
alarmAudio.loop = true;

let alarmActive = false;
let muted = localStorage.getItem("alarmMuted") === "true";

// ===== Alarm control =====
function playAlarm() {
    if (muted) return;

    if (!alarmActive) {
        alarmAudio.currentTime = 0;
        alarmAudio.play().catch(() => {});
        alarmActive = true;
    }
}

function stopAlarm() {
    if (alarmActive) {
        alarmAudio.pause();
        alarmAudio.currentTime = 0;
        alarmActive = false;
    }
}

// ===== Alarm logs =====
function logAlarms(data) {

    const alarms = data.alarms || {};
    const ewt    = data.window?.last_ewt ?? null;

    let history = JSON.parse(localStorage.getItem("alarmHistory") || "[]");
    let prev    = JSON.parse(localStorage.getItem("lastAlarms") || "{}");

    const now = new Date().toISOString();

    for (const [key, val] of Object.entries(alarms)) {

        if (val === true && prev[key] !== true) {

            history.push({
                alarm: key,
                time: now,
                ewt: ewt,
                run: data.run ?? null,
                detector: getDetector()
            });
        }
    }

    if (history.length > 500) {
        history = history.slice(history.length - 500);
    }

    localStorage.setItem("alarmHistory", JSON.stringify(history));
    localStorage.setItem("lastAlarms", JSON.stringify(alarms));
}

// ===== Alarm helpers =====
function formatAlarm(name) {

    const map = {
        header_error: "Corrupt Header",
        ewt_order_error: "EWT Repeated / Backwards",
        ewt_gap_error: "Missing Event Windows",
        dtc_clock_error: "DTC Clock Mismatch",
        adc_clock_error: "ADC Clock Mismatch",
        clock_drift_error: "ADC/DTC Clock Drift",
        data_flag_error: "DAQ Data Flags",
        raw_length_error: "Raw Length Error",
        pulse_rate_error: "Pulse Rate",
        transition_error: "Spill Transition Error",
        cleared: "Cleared",
        // older producer versions
        ewt_error: "EWT Error",
        clock_error: "Clock Drift",
        correlation_error: "Timing Correlation"
    };

    let label = map[name] || name
        .replace(/_/g, " ")
        .replace(/\b\w/g, c => c.toUpperCase());

    return label;
}

// ===== Sound UI =====
function toggleMute() {
    muted = !muted;
    localStorage.setItem("alarmMuted", muted);

    if (muted) stopAlarm();

    updateSoundUI();
}

function updateSoundUI() {
    const icon = document.getElementById("soundIcon");
    const text = document.getElementById("soundText");
    const btn  = document.getElementById("soundToggle");

    if (!icon || !text || !btn) return;

    btn.classList.remove("active", "muted");

    if (muted) {
        icon.setAttribute("data-lucide", "volume-x");
        text.textContent = "Sound OFF";
        btn.classList.add("muted");
    } else {
        icon.setAttribute("data-lucide", "volume-2");
        text.textContent = "Sound ON";
        btn.classList.add("active");
    }

    lucide.createIcons();
}

// ===== Theme =====
function updateThemeUI() {
    const icon = document.getElementById("themeIcon");
    const text = document.getElementById("themeText");

    if (!icon || !text) return;

    const isLight = document.documentElement.classList.contains("light");

    if (isLight) {
        icon.setAttribute("data-lucide", "sun");
        text.textContent = "Light Mode";
    } else {
        icon.setAttribute("data-lucide", "moon");
        text.textContent = "Dark Mode";
    }

    lucide.createIcons();
}

function applyTheme(theme) {
    const root = document.documentElement;

    if (theme === "light") {
        root.classList.add("light");
    } else {
        root.classList.remove("light");
    }
    updateThemeUI();
}

// Dataset colours: the bright dark-mode colour and its darker light-mode
// counterpart (>= 3:1 on the light cards, most >= 4.5:1). applyThemeToChart
// swaps any dataset colour found here to the current theme's version.
const STM_THEME_COLORS = [
    ["#00e5ff", "#006b7a"],  // cyan data
    ["#ffcc00", "#8a5a00"],  // yellow points / warn
    ["#00ffaa", "#065f46"],  // green ok
    ["#4caf50", "#1b5e20"],
    ["#7ee787", "#2e7d32"],
    ["#ff9800", "#8a4200"],  // orange warn
    ["#ff9f43", "#c2410c"],  // fit model
    ["#ff6b6b", "#b3261e"],  // red
    ["#ff5252", "#a31515"],
    ["#f44336", "#9b1c1c"],
    ["#9e9e9e", "#5f6b7a"]   // neutral grey (baseline diagnostic)
];

function stmThemeColor(color, light = document.documentElement.classList.contains("light")) {
    if (typeof color !== "string") return color;
    const c = color.toLowerCase();
    for (const [dark, lite] of STM_THEME_COLORS) {
        if (c === dark || c === lite) return light ? lite : dark;
    }
    return color;
}

// Recolour one Chart.js chart for the current theme. toggleTheme() calls this
// for every chart a page lists in window.charts, and it runs once on page load.
// A page may define its own applyThemeToChart() after this script to override it.
function applyThemeToChart(chart) {
    if (!chart || !chart.options) return;

    const light = document.documentElement.classList.contains("light");

    for (const ds of chart.data?.datasets || []) {
        for (const key of ["borderColor", "backgroundColor", "pointBackgroundColor", "pointBorderColor"]) {
            if (typeof ds[key] === "string") ds[key] = stmThemeColor(ds[key], light);
        }
    }
    const text = light ? "#111" : "#eee";
    const grid = light ? "rgba(0,0,0,0.1)" : "rgba(255,255,255,0.2)";

    for (const axis of Object.values(chart.options.scales || {})) {
        if (axis.ticks) axis.ticks.color = text;
        if (axis.grid) axis.grid.color = grid;
        if (axis.title) axis.title.color = text;
    }

    const legendLabels = chart.options.plugins?.legend?.labels;
    if (legendLabels) legendLabels.color = text;

    chart.update("none");
}

// Charts are built with the dark-mode colours; in light mode swap them once
// the page's scripts have run.
window.addEventListener("load", () => {
    if (document.documentElement.classList.contains("light") && window.charts) {
        window.charts.forEach(c => applyThemeToChart(c));
    }
});

function toggleTheme() {
    const root = document.documentElement;

    root.classList.toggle("light");

    const isLight = root.classList.contains("light");
    localStorage.setItem("theme", isLight ? "light" : "dark");

    if (window.charts) {
        window.charts.forEach(c => applyThemeToChart(c));
    }

    updateThemeUI();
}

// ===== Alarm rendering =====
function renderAlarms(containerId, alarms, keys) {
    const el = document.getElementById(containerId);
    if (!el) return;

    let html = "";

    for (const key of keys) {
        const val = alarms[key];
        const cls = val ? getAlarmSeverity(key) : "ok";

        html += `
            <div class="${cls}">
                ${formatAlarm(key)}: ${val}
            </div>
        `;
    }

    el.innerHTML = html;

    lucide.createIcons();
}

// ===== Banner updater =====
function updateBanner(data) {
    const banner = document.getElementById("banner");
    if (!banner) return;

    const stopped = isSystemStopped(data);
    const badKeys = getActiveAlarms(data);
    const outdatedText = isDqmOutdated(data) ? `${DQM_OUTDATED_TEXT} | ` : "";
    const hasAlarm = badKeys.length > 0;
    // The producer still writes while the same header repeats; say so.
    const staleText = data.stale ? "DATA STALLED (EWT not advancing) | " : "";

    if (data.run !== undefined) {
        setRun(data.run);
    }
    const run = data.run ?? getRun() ?? "N/A";
    const subrun = data.subrun ?? "N/A";

    const isOnSpill = data.spill?.end ?? false;
    const spillText = isOnSpill ? "ON SPILL" : "OFF SPILL";
    const spillClass = isOnSpill ? "spill-on" : "spill-off";

    const time = new Date().toLocaleTimeString();

    if (stopped) {
        // Same information as usual, from the last data received, with the
        // warning in front. The alarms are the last known ones, so no sound.
        banner.classList.remove("ok", "bad");
        banner.classList.add("warn");

        const lastAlarms = hasAlarm
            ? ` | last alarms: ${badKeys.map(formatAlarm).join(", ")}`
            : "";
        banner.innerHTML = `
            ${escapeHtml(noNewDataText(data))} |
            Run ${run}.${subrun} | <span class="${spillClass}">${spillText}</span>
            ${outdatedText ? `| ${outdatedText.replace(/ \| $/, "")}` : ""}${lastAlarms}
            <span class="time">(${time})</span>
        `;
        updateTabTitle(data, "stopped");

        stopAlarm();
        lucide.createIcons();
        return;
    }

    banner.classList.remove("ok", "warn", "bad");

    // Red and sound only for "bad" alarms or stalled data; warnings are amber.
    const level = data.stale ? "bad" : alarmLevel(data);

    if (level === "bad") {
        banner.classList.add("bad");

        banner.innerHTML = `
            Run ${run}.${subrun} | <span class="${spillClass}">${spillText}</span> | ${outdatedText}${staleText}${badKeys.map(formatAlarm).join(" | ")}
            <span class="time">(${time})</span>
        `;
        updateTabTitle(data, "alarm", badKeys.length);

        playAlarm();
    } else if (hasAlarm) {
        banner.classList.add("warn");

        banner.innerHTML = `
            Run ${run}.${subrun} | <span class="${spillClass}">${spillText}</span> | ${outdatedText}${badKeys.map(formatAlarm).join(" | ")}
            <span class="time">(${time})</span>
        `;
        updateTabTitle(data, "alarm", badKeys.length);

        stopAlarm();
    } else {
        banner.classList.add(outdatedText ? "warn" : "ok");

        banner.innerHTML = `
            Run ${run}.${subrun} | <span class="${spillClass}">${spillText}</span> | ${outdatedText || "System OK"}
            <span class="time">(${time})</span>
        `;
        updateTabTitle(data, outdatedText ? "outdated" : "ok");

        stopAlarm();
    }

    localStorage.setItem("alarmActive", hasAlarm);
    logAlarms(data);

    lucide.createIcons();
}

// ===== Timestamp =====
function updateTimestamp() {
    const el = document.getElementById("lastUpdate");
    if (!el) return;

    el.textContent = "Last update: " + new Date().toLocaleTimeString();
}

window.addEventListener("load", () => {

    muted = localStorage.getItem("alarmMuted") === "true";

    updateSoundUI();
    updateThemeUI();

    if (localStorage.getItem("alarmActive") === "true") {
        playAlarm();
    }

    lucide.createIcons();
});

// ===== Browser tab title =====
// Prefix the tab title with the state, e.g. "⚠ 2 alarms – STM DQM - HPGe
// Overview", so a problem shows even when the window is in the background.
// Inside the ots desktop the browser tab shows the desktop's title, so the
// prefix is put there as well (one entry per detector, e.g. "HPGe: ⚠ 2 alarms").
const STM_BASE_TITLE = document.title;
const tabTitleStates = {};  // stream key -> label

function tabTitleLabel(state, alarmCount = 0) {
    switch (state) {
        case "stopped":  return "⏸ No data";
        case "outdated": return "⚠ DQM out of date";
        case "alarm":    return `⚠ ${alarmCount} alarm${alarmCount === 1 ? "" : "s"}`;
        default:         return "";
    }
}

function detectorLabel(key) {
    const k = String(key).toLowerCase();
    if (k === "hpge" || k === "0") return "HPGe";
    if (k === "labr" || k === "1") return "LaBr";
    return k;
}

function updateTabTitle(data, state, alarmCount = 0) {
    const key = dataStreamKey(data);
    tabTitleStates[key] = tabTitleLabel(state, alarmCount);

    const keys = Object.keys(tabTitleStates).filter(k => tabTitleStates[k]);
    let prefix = "";
    if (keys.length === 1 && Object.keys(tabTitleStates).length === 1) {
        prefix = tabTitleStates[keys[0]];
    } else if (keys.length) {
        prefix = keys.map(k => `${detectorLabel(k)}: ${tabTitleStates[k]}`).join(" | ");
    }
    document.title = prefix ? `${prefix} – ${STM_BASE_TITLE}` : STM_BASE_TITLE;

    // Same-origin ots desktop around this page: show the state in its title too.
    try {
        const top = window.top;
        if (!top || top === window) return;
        if (top.__stmBaseTitle === undefined) top.__stmBaseTitle = top.document.title;
        top.__stmTitleStates = top.__stmTitleStates || {};
        top.__stmTitleStates[detectorLabel(key)] = tabTitleStates[key];
        const parts = Object.entries(top.__stmTitleStates)
            .filter(([, label]) => label)
            .map(([det, label]) => `${det}: ${label}`);
        top.document.title = parts.length
            ? `${parts.join(" | ")} – ${top.__stmBaseTitle}`
            : top.__stmBaseTitle;
    } catch {
        // desktop on another origin: only this page's own title is set
    }
}

// ===== Polling =====
// Run fn every ms while the page is visible. While the browser tab is hidden it
// runs every hiddenMs instead (slower, but alarms still sound), and once more
// as soon as the tab is shown again. Pages that build their history from the
// polls (Trends) keep their normal rate with setInterval.
const HIDDEN_POLL_MS = 5000;

function startPolling(fn, ms, hiddenMs = HIDDEN_POLL_MS) {
    let lastRun = Date.now();
    const tick = Math.min(ms, 1000);

    setInterval(() => {
        const period = document.hidden ? Math.max(ms, hiddenMs) : ms;
        if (Date.now() - lastRun + tick / 2 < period) return;
        lastRun = Date.now();
        fn();
    }, Math.min(ms, tick));

    document.addEventListener("visibilitychange", () => {
        if (!document.hidden) {
            lastRun = Date.now();
            fn();
        }
    });
}
