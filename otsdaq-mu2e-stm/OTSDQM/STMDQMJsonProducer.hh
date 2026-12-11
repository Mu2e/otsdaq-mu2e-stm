#ifndef OTS_STMDQMJSONPRODUCER_HH
#define OTS_STMDQMJSONPRODUCER_HH

#include "art/Framework/Core/EDAnalyzer.h"
#include "art/Framework/Principal/Event.h"

#include "artdaq-core/Data/Fragment.hh"

#include "fhiclcpp/types/Atom.h"
#include "fhiclcpp/types/Comment.h"
#include "fhiclcpp/types/Name.h"
#include "fhiclcpp/types/Table.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ots
{

// Live monitoring of the STM RAW headers. Every RAW header (one per 100 us event
// window) is checked against the previous one of the same detector:
//   * EWT continuity: gaps (missing windows), duplicates, steps backwards
//   * clock consistency: dDTC and dADC must equal dEWT times the nominal DTC /
//     ADC clock ticks per window (within a tolerance); the ADC/DTC rate ratio over an
//     interval gives the relative clock drift in ppm
//   * header integrity: anchor words, badData / missing flags, raw length
//   * detector activity: pulse (PH) rate and ZS occupancy
// Counters are kept per status interval (statusInterval, default 0.5 s) and per
// run; alarms are evaluated at the end of each interval and every change of the
// set of active alarms is appended to the per-run alarm log.
// The energy spectrum, peak fits and muon normalization are produced by
// STMSpectrumProducer.
class STMDQMJsonProducer : public art::EDAnalyzer
{
  public:
	struct Config
	{
		fhicl::Atom<std::string> moduleTag{fhicl::Name("moduleTag")};
		fhicl::Atom<std::string> jsonBasePath{fhicl::Name("jsonBasePath")};
		fhicl::Atom<std::string> logBasePath{fhicl::Name("logBasePath")};

		fhicl::Atom<size_t> fitWindow{
		    fhicl::Name("fitWindow"),
		    fhicl::Comment("Unused: the DTC-vs-EWT slope fit was replaced by per-step "
		                   "clock checks. Kept so existing configurations validate."),
		    200};
		fhicl::Atom<double> statusInterval{
		    fhicl::Name("statusInterval"),
		    fhicl::Comment("Seconds between status writes; metrics and alarms are "
		                   "evaluated over each interval"),
		    0.5};
		// Trend history for the Trends page: status intervals are summed into
		// trend bins; the last trendPoints bins of the current run are kept in
		// <jsonBasePath>trends/stm_trend_<detector>.json.
		fhicl::Atom<double> trendInterval{
		    fhicl::Name("trendInterval"),
		    fhicl::Comment("Seconds per trend point (summed status intervals)"),
		    10.0};
		fhicl::Atom<size_t> trendPoints{
		    fhicl::Name("trendPoints"),
		    fhicl::Comment("Trend points kept per detector (default 720 x 10 s = 2 h)"),
		    720};

		fhicl::Atom<double> adcSampleRate{fhicl::Name("adcSampleRate"),
		                                  fhicl::Comment("ADC sampling rate [Hz]"),
		                                  300.0e6};
		fhicl::Atom<int>    adcSamplesPerEWT{
		    fhicl::Name("adcSamplesPerEWT"),
		    fhicl::Comment("Nominal ADC samples per event window (300 MHz x 100 us): the "
		                   "nominal raw length when raw samples are sent"),
		    30000};
		fhicl::Atom<int> rawLengthTolerance{
		    fhicl::Name("rawLengthTolerance"),
		    fhicl::Comment(
		        "Allowed |raw length - adcSamplesPerEWT| [samples]. The ADC clock is "
		        "not locked to the DTC clock, so a window now and then holds one more "
		        "ADC clock tick (4 samples): 30004 instead of 30000. Loose while "
		        "commissioning; optimal 8"),
		    400};  // optimal as of 2026-12-08: 8 (observed 30000 and 30004 only)
		fhicl::Atom<double> adcClockTicksPerEWT{
		    fhicl::Name("adcClockTicksPerEWT"),
		    fhicl::Comment("ADC clock counter ticks per event window (75 MHz x 100 us: "
		                   "the counter advances once per 4 samples)"),
		    7500.0};
		fhicl::Atom<double> dtcTicksPerEWT{
		    fhicl::Name("dtcTicksPerEWT"),
		    fhicl::Comment("DTC clock ticks per event window (40 MHz x 100 us)"),
		    4000.0};
		// COMMISSIONING: the four limits below (rawLengthTolerance above, dtcTolerance,
		// adcTolerance, maxClockDriftPpm) are deliberately loose so the shifters do
		// not get alarms while the clocks are being understood. The values measured
		// on run 125932 subrun 121 (Cs-137 + Eu-152 source, 1.5 M windows per
		// detector) are kept next to each default as "optimal": tighten to those
		// once the behaviour is confirmed.
		fhicl::Atom<int> dtcTolerance{
		    fhicl::Name("dtcTolerance"),
		    fhicl::Comment(
		        "Allowed |dDTC - dEWT * dtcTicksPerEWT| per header step [ticks]; "
		        "loose while commissioning; optimal 1"),
		    100};  // optimal as of 2026-12-08: 1 (observed deviation 0 on every step)
		fhicl::Atom<int> adcTolerance{
		    fhicl::Name("adcTolerance"),
		    fhicl::Comment(
		        "Allowed |dADC - dEWT * adcClockTicksPerEWT| per header step [ADC clock "
		        "ticks]; loose while commissioning; optimal 2"),
		    100};  // optimal as of 2026-12-08: 2 (observed steps 7500 or 7501)

		fhicl::Atom<double> maxLostFraction{
		    fhicl::Name("maxLostFraction"),
		    fhicl::Comment("ewt_gap_error when more than this fraction of the event "
		                   "windows in an interval is missing"),
		    1.0e-3};
		fhicl::Atom<double> maxClockDriftPpm{
		    fhicl::Name("maxClockDriftPpm"),
		    fhicl::Comment("clock_drift_error when the ADC/DTC clock rate ratio differs "
		                   "from nominal by more than this [ppm]; loose while "
		                   "commissioning; optimal 10"),
		    100.0};  // optimal as of 2026-12-08: 10 (measured +0.89 ppm, 0.85 to 0.91)
		fhicl::Atom<double> minPulseRate{
		    fhicl::Name("minPulseRate"),
		    fhicl::Comment("pulse_rate_error below this PH rate per live second [Hz]; "
		                   "0 disables"),
		    1.0};
		fhicl::Atom<double> maxPulseRate{
		    fhicl::Name("maxPulseRate"),
		    fhicl::Comment("pulse_rate_error above this PH rate per live second [Hz]; "
		                   "0 disables"),
		    1.0e6};
		fhicl::Atom<double> pulseRateWindowSeconds{
		    fhicl::Name("pulseRateWindowSeconds"),
		    fhicl::Comment("pulse_rate_error is judged on the PH pulses summed over at "
		                   "least this much live time [s], not on each status "
		                   "interval: a low-rate detector (e.g. HPGe with a source) "
		                   "often has no pulse in one short interval"),
		    5.0};
		fhicl::Atom<int> debugRawHeaders{
		    fhicl::Name("debugRawHeaders"),
		    fhicl::Comment("Print the header and decoded fields of the first N RAW "
		                   "fragments of each detector to stdout (no sample data); "
		                   "0 disables"),
		    2};
	};

	using Parameters = art::EDAnalyzer::Table<Config>;
	explicit STMDQMJsonProducer(Parameters const& p);

	void analyze(art::Event const& e) override;
	void endJob() override;

	// Alarm names, in the order of ChannelState::alarms.
	static constexpr int                             kNumAlarms = 10;
	static const std::array<const char*, kNumAlarms> kAlarmNames;

  private:
	using Clock     = std::chrono::steady_clock;
	using TimePoint = Clock::time_point;

	Config cfg_;

	// Counts over one status interval; summed into the run totals.
	struct Counters
	{
		uint64_t events = 0;  // RAW headers with valid anchors

		// EWT continuity (steps between consecutive valid headers)
		uint64_t ewtGaps = 0, ewtMissing = 0, ewtDuplicates = 0, ewtBackwards = 0;

		// Clock consistency
		uint64_t dtcMismatches = 0, adcMismatches = 0;
		int64_t  maxDtcDeviation = 0,
		         maxAdcDeviation = 0;  // |deviation|, DTC / ADC clock ticks
		uint64_t cleanSteps      = 0;  // EWT advanced, DTC and ADC within tolerance
		double   sumDEWT = 0.0, sumDDTC = 0.0, sumDADC = 0.0;  // over clean steps

		// Header integrity
		uint64_t headerErrors = 0, badDataFlags = 0, missingFlags = 0;
		uint64_t rawLengthErrors = 0, rawPrescaled = 0, zsPrescaled = 0;

		// Detector activity
		uint64_t pulses = 0, zsRegions = 0, zsSamples = 0;

		// Spill
		uint64_t onSpill = 0, spillTransitions = 0, ewtTransitionIssues = 0;

		void add(Counters const& o);
	};

	// One trend bin: metrics over trendInterval seconds of summed status intervals.
	struct TrendPoint
	{
		std::time_t timestamp = 0;
		int         subrun    = 0;
		double      eventRate = 0.0, lostFraction = 0.0, pulseRate = 0.0;
		uint64_t    ewtMissing = 0, dtcMismatches = 0, adcMismatches = 0;
		bool        driftValid    = false;
		double      clockDriftPpm = 0.0;
	};

	struct ChannelState
	{
		int  lastRun     = -1;
		bool initialized = false;

		uint64_t prevEWT = 0, prevDTC = 0, prevADC = 0;
		bool     prevSpill = true;

		// Current interval
		Counters window;
		uint64_t firstEWT = 0, lastEWT = 0;
		Counters run;  // closed intervals of this run
		uint64_t totalEvents = 0;

		// Alarms of the last closed interval
		std::array<bool, kNumAlarms> alarms{};

		// Pulse rate judged over pulseRateWindowSeconds of live time: the pulses
		// and live time summed so far, and the last judged rate and alarm, which
		// hold until the next judgement.
		uint64_t ratePulses = 0;
		double   rateLiveSeconds = 0.0;
		bool     rateJudged = false, pulseRateAlarm = false;
		double   judgedPulseRate = 0.0, judgedLiveSeconds = 0.0;

		// Alarm log entries not yet written; they belong to run lastRun.
		std::vector<std::string> alarmBuffer;

		// Trend bin being filled, and the closed bins of this run (oldest first).
		Counters               trendBin;
		double                 trendSeconds = 0.0;
		std::deque<TrendPoint> trend;

		TimePoint lastWrite{};
		TimePoint lastDataTime{};
		bool      stale       = false;
		int       repeatedEWT = 0;
	};

	// Interval metrics derived from the counters.
	struct Metrics
	{
		double seconds = 0.0, eventRate = 0.0, liveFraction = 0.0, lostFraction = 0.0;
		double dtcTicksPerEWT = 0.0, adcTicksPerEWT = 0.0, adcSamplesPerEWT = 0.0;
		double clockDriftPpm = 0.0;
		double liveSeconds = 0.0, pulseRate = 0.0, pulsesPerEvent = 0.0;
		double zsRegionsPerEvent = 0.0, zsOccupancy = 0.0, onSpillFraction = 0.0;
	};

	std::unordered_map<int, ChannelState> channels_;

	// RAW headers printed so far per channel (debugRawHeaders), over the whole job.
	std::unordered_map<int, int> rawHeadersDumped_;

	// Time source; replaceable for tests.
	std::function<TimePoint()> clock_ = [] { return Clock::now(); };

	Metrics computeMetrics(Counters const& c, double seconds) const;
	void    addTrendInterval(
	    int ch, ChannelState& s, int run, int subrun, double seconds) const;
	void        writeTrendJson(int ch, ChannelState const& s, int run) const;
	std::string makeTrendPath(int ch) const;
	std::array<bool, kNumAlarms> evaluateAlarms(Counters const& c,
	                                            Metrics const&  m,
	                                            bool            pulseRateAlarm) const;
	void judgePulseRate(ChannelState& s, Counters const& w, Metrics const& m) const;
	void                         closeInterval(
	    int ch, ChannelState& s, int run, int subrun, bool onSpill, TimePoint now);

	void writeStatusJson(int                 ch,
	                     ChannelState const& s,
	                     Metrics const&      m,
	                     int                 run,
	                     int                 subrun,
	                     bool                onSpill,
	                     std::time_t         timestamp) const;
	void flushAlarmLog(int ch, ChannelState& s) const;

	// Print one RAW header and what the producer reads from it (debugRawHeaders).
	void dumpRawHeader(int                     ch,
	                   int                     index,
	                   art::Event const&       event,
	                   artdaq::Fragment const& container,
	                   size_t                  block,
	                   artdaq::Fragment const& inner,
	                   ChannelState const&     s) const;

	std::string makeJsonPath(int ch) const;
	std::string makeLogPath(int ch, int run) const;
};

}  // namespace ots

#endif
