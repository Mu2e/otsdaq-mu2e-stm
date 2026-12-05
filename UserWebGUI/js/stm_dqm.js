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
        adcSamplesPerEWT: num(c.adc_samples_per_ewt, 300),
        dtcTicksPerEWT: num(c.dtc_ticks_per_ewt, 4000),
        eventWindowUs: num(c.event_window_us, 100),
        dtcTolerance: num(c.dtc_tolerance, 2),
        adcTolerance: num(c.adc_tolerance, 1),
        maxLostFraction: num(c.max_lost_fraction, 1e-3),
        maxClockDriftPpm: num(c.max_clock_drift_ppm, 100),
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
    const pulseRate = Number(d.pulse_rate_hz) || 0;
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
        pulse: events > 0 && ((cfg.minPulseRate > 0 && pulseRate < cfg.minPulseRate) ||
                              (cfg.maxPulseRate > 0 && pulseRate > cfg.maxPulseRate)) ? "warn" : "ok",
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

let stoppedSince = null;

function isSystemStopped(data, timeoutSec = 45, refSec = 60) {

    const age = getDataAgeSeconds(data);

    if (age <= timeoutSec) {
        stoppedSince = null;
        return false;
    }

    if (stoppedSince === null) {
        stoppedSince = Date.now();
        return false;
    }

    const staleFor = (Date.now() - stoppedSince) / 1000;

    return staleFor > refSec;
}

function getSystemState(data) {
    if (!data) return "unknown";
    if (isSystemStopped(data)) return "stopped";
    if (getActiveAlarms(data).length > 0) return "alarm";
    return "ok";
}

// ===== Line set (from the STMSpectrumProducer snapshot) =====
// The producer's fcl parameter `mode` picks the lines it fits. It writes them in
// slot order: two normalization lines and one check-only line
// (contributes_to_nmu false).
//   BEAM:   347 keV, 844 keV (check), 1809 keV
//   SOURCE: Cs-137 662 keV, Co-60 1332 keV (check), Eu-152 344 keV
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
    return parts[0].replace(/^([A-Za-z]+)(\d+)$/, "$1-$2") + " " + keV;
}

// Snapshots written before the mode existed have no `mode`: they are BEAM.
function stmLineSet(snapshot) {
    const raw = snapshot?.normalization?.run?.lines;
    const lines = (Array.isArray(raw) && raw.length > 0)
        ? raw.map(l => ({ name: l.name, energy: Number(l.energy_keV), contributes: !!l.contributes_to_nmu }))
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
function stmNormSymbolHtml(mode) { return mode === "SOURCE" ? "integral counts" : "N<sub>μ</sub>"; }
function stmNormSymbolText(mode) { return mode === "SOURCE" ? "integral counts" : "Nμ"; }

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
        el.textContent = mode === "SOURCE" ? "Source" : "Beam";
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
    return { key, snapshot };
}

// Latest snapshot, cached: pages polling every second only re-download the
// full snapshot when a new subrun has completed.
let normalizationCache = { key: null, snapshot: null };

async function getLatestNormalizationSnapshot(detector = getDetector()) {
    const update = await fetchNormalizationSnapshot(normalizationCache.key, detector);
    if (update) normalizationCache = update;
    return normalizationCache.snapshot;
}

// erf, Abramowitz & Stegun 7.1.26 (|error| < 1.5e-7): enough for display.
function stmErf(x) {
    const s = x < 0 ? -1 : 1;
    x = Math.abs(x);
    const t = 1 / (1 + 0.3275911 * x);
    const y = 1 - (((((1.061405429 * t - 1.453152027) * t) + 1.421413741) * t - 0.284496736) * t +
                    0.254829592) * t * Math.exp(-x * x);
    return s * y;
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

// FWHM [keV] of the producer's resolution model at energy E [keV].
function stmFwhmKeV(spectrum, energy) {
    const r = spectrum?.resolution || {};
    const noise = Number(r.noise_keV) || 0, stat = Number(r.stat_keV_sqrt) || 0, drift = Number(r.drift) || 0;
    const e = Math.max(0, energy);
    return Math.sqrt(noise * noise + stat * stat * e + (drift * e) * (drift * e));
}

// The producer's fitted model per bin: global background, replaced around each
// beam line by that line's local background
//   max(1, global) * (p0 + p1 t + p2 t^2 + p3 t^3),  t = (adc - centre_adc) / half_width_adc,
// plus the bin-integrated peaks.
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
    for (const p of (spectrum.peaks || [])) {
        const mean = Number(p.mean), sigma = Number(p.sigma), area = Number(p.area);
        if (!p.found || !(sigma > 0) || !(area > 0) || !Number.isFinite(mean)) continue;
        const first = Math.max(0, Math.floor((mean - 8 * sigma) / w) - 1);
        const last = Math.min(hist.length - 1, Math.floor((mean + 8 * sigma) / w) + 1);
        for (let i = first; i <= last; i++) {
            if (windowsOnly && model[i] === null) continue;  // tails outside the window
            model[i] += area * stmBinFraction(i, w, mean, sigma);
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

// Recolour one Chart.js chart for the current theme. toggleTheme() calls this
// for every chart a page lists in window.charts. A page may define its own
// applyThemeToChart() after this script to override it.
function applyThemeToChart(chart) {
    if (!chart || !chart.options) return;

    const light = document.documentElement.classList.contains("light");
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

    if (stopped) {
        banner.classList.remove("ok", "bad");
        banner.classList.add("warn");

        banner.innerHTML = `
            DATA STOPPED | Last update ${Math.floor(getDataAgeSeconds(data))}s ago
        `;

        stopAlarm();
        lucide.createIcons();
        return;
    }

    const badKeys = getActiveAlarms(data);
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

    banner.classList.remove("ok", "bad");

    if (hasAlarm || data.stale) {
        banner.classList.add("bad");

        banner.innerHTML = `
            Run ${run}.${subrun} | <span class="${spillClass}">${spillText}</span> | ${staleText}${badKeys.map(formatAlarm).join(" | ")}
            <span class="time">(${time})</span>
        `;

        playAlarm();
    } else {
        banner.classList.add("ok");

        banner.innerHTML = `
            Run ${run}.${subrun} | <span class="${spillClass}">${spillText}</span> | System OK
            <span class="time">(${time})</span>
        `;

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
