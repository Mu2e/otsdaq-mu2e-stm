#include "STMDQMJsonProducer.hh"

#include "art/Framework/Core/ModuleMacros.h"
#include "art/Framework/Principal/Event.h"
#include "cetlib_except/exception.h"

#include "artdaq-core-mu2e/Overlays/STMFragment.hh"

#include <artdaq-core/Data/ContainerFragment.hh>
#include <artdaq-core/Data/Fragment.hh>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <system_error>

using namespace ots;

const std::array<const char*, STMDQMJsonProducer::kNumAlarms>
    STMDQMJsonProducer::kAlarmNames = {"header_error",
                                       "ewt_order_error",
                                       "ewt_gap_error",
                                       "dtc_clock_error",
                                       "adc_clock_error",
                                       "clock_drift_error",
                                       "data_flag_error",
                                       "raw_length_error",
                                       "pulse_rate_error",
                                       "transition_error"};

namespace
{
// Indices into kAlarmNames / ChannelState::alarms.
enum AlarmIndex : int
{
	kHeaderError = 0,  // RAW header without valid anchor words
	kEwtOrder,         // EWT repeated or went backwards
	kEwtGap,           // fraction of missing event windows above maxLostFraction
	kDtcClock,         // dDTC inconsistent with dEWT
	kAdcClock,         // dADC inconsistent with dEWT
	kClockDrift,       // ADC/DTC rate ratio off nominal by more than maxClockDriftPpm
	kDataFlag,         // badData or missing flag set by the DAQ
	kRawLength,  // raw length neither 0 (not sent) nor adcSamplesPerEWT +- tolerance
	kPulseRate,  // PH rate outside [minPulseRate, maxPulseRate]
	kTransition  // spill transition with an EWT discontinuity (disabled)
};
static_assert(kTransition + 1 == STMDQMJsonProducer::kNumAlarms, "alarm table size");

// Inner fragment ID of the explicit end-of-subrun marker. It has no STM
// header, so it must not be decoded as an STMFragment.
constexpr int kEndOfSubRunFragmentID = 4;

// Max alarm entries kept in memory if the log cannot be written.
constexpr size_t kMaxBufferedAlarms = 1000;

// Version of the status JSON layout. The web pages compare it with the version
// they were written for and warn when the producer is older. Increase it
// whenever fields the pages read are added, renamed or removed, and update
// STM_DQM_SCHEMA_VERSION in UserWebGUI/js/stm_dqm.js to match.
constexpr int kStatusSchemaVersion = 3;

// Data is stale after this many identical EWTs in a row, or this long without a new EWT.
constexpr int    kStaleRepeats = 100;
constexpr double kStaleSeconds = 5.0;

// Clean steps needed before the clock drift is evaluated (resolution of the
// ADC/DTC ratio is ~1 tick over the summed DTC span).
constexpr uint64_t kMinDriftSteps = 100;

// Channel to detector
std::string detectorName(int ch)
{
	if(ch == 0)
		return "hpge";
	if(ch == 1)
		return "labr";
	return "unknown";
}

// Name of RAW header word i as the producer reads it, for the debug dump.
const char* rawHeaderWordName(size_t i, bool legacy)
{
	static const char* const kNames[] = {
	    "ANCHOR_START", "EWT_0",    "EWT_1",       "EWT_2",    "ADCclk_0", "ADCclk_1",
	    "ADCclk_2",     "ADCclk_3", "Ch_DTCclk_0", "DTCclk_1", "DTCclk_2", "DTCclk_3",
	    "EM_0",         "EM_1",     "EM_2_DRTDC",  "FLAGS",    "RAW_LEN",  "ZS_REGIONS",
	    "ZS_LEN",       "PH_NUM",   "ANCHOR_END"};
	if(legacy)
	{
		if(i == stm::RawHeaderLegacy::PRESCALE)
			return "PRESCALE";
		if(i == stm::RawHeaderLegacy::DATA_FLAGS)
			return "DATA_FLAGS";
		if(i == stm::RawHeaderLegacy::ANCHOR_END)
			return "ANCHOR_END";
		if(i == stm::RawHeader::ANCHOR_END)
			return "(unused)";
	}
	return i < sizeof(kNames) / sizeof(kNames[0]) ? kNames[i] : "?";
}

// JSON has no inf/NaN literals: write non-finite values as 0.
struct Num
{
	double v;
};
std::ostream& operator<<(std::ostream& out, Num n)
{ return out << (std::isfinite(n.v) ? n.v : 0.0); }

const char* jsonBool(bool b) { return b ? "true" : "false"; }

// Write `content` to `path` atomically (temporary file + rename).
bool writeFileAtomically(std::string const& path, std::string const& content)
{
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
	if(ec)
		return false;

	const std::string tmp = path + ".tmp";
	{
		std::ofstream out(tmp, std::ios::out | std::ios::trunc);
		if(!out)
			return false;
		out << content;
		out.close();
		if(!out)
		{
			std::remove(tmp.c_str());
			return false;
		}
	}
	if(std::rename(tmp.c_str(), path.c_str()) != 0)
	{
		std::remove(tmp.c_str());
		return false;
	}
	return true;
}

// Write <logDir>/stm_alarm_runs_<detector>.json: every run with an alarm log for
// this detector, newest first, so the Alarms page can offer the recent runs
// (the web server cannot list the directory).
void writeAlarmRunIndex(std::filesystem::path const& logDir, std::string const& detector)
{
	const std::string prefix = "stm_alarm_log_" + detector + "_run_";
	const std::string suffix = ".json";

	std::vector<long long> runs;
	std::error_code        ec;
	for(auto const& file : std::filesystem::directory_iterator(logDir, ec))
	{
		const std::string name = file.path().filename().string();
		if(name.size() <= prefix.size() + suffix.size() || name.rfind(prefix, 0) != 0 ||
		   name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0)
			continue;
		const std::string number =
		    name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
		if(number.empty() || number.find_first_not_of("0123456789") != std::string::npos)
			continue;
		runs.push_back(std::stoll(number));
	}
	if(ec)
		return;

	std::sort(runs.begin(), runs.end(), std::greater<long long>());
	runs.erase(std::unique(runs.begin(), runs.end()), runs.end());

	std::ostringstream out;
	out << "{\"detector\":\"" << detector << "\",\"runs\":[";
	for(size_t i = 0; i < runs.size(); ++i)
		out << (i ? "," : "") << runs[i];
	out << "]}\n";
	writeFileAtomically((logDir / ("stm_alarm_runs_" + detector + ".json")).string(),
	                    out.str());
}

// Split a JSON array of objects (the alarm log) back into its top-level entries.
std::vector<std::string> readLogEntries(std::string const& path)
{
	std::vector<std::string> entries;
	std::ifstream            in(path);
	if(!in.good())
		return entries;

	std::stringstream buffer;
	buffer << in.rdbuf();
	const std::string content = buffer.str();

	size_t pos = 0;
	while((pos = content.find('{', pos)) != std::string::npos)
	{
		int    depth  = 0;
		size_t closed = std::string::npos;
		for(size_t i = pos; i < content.size(); ++i)
		{
			if(content[i] == '{')
				++depth;
			else if(content[i] == '}' && --depth == 0)
			{
				closed = i;
				break;
			}
		}
		// A truncated file has an unterminated entry: stop rather than loop forever.
		if(closed == std::string::npos)
			break;
		entries.push_back(content.substr(pos, closed - pos + 1));
		pos = closed + 1;
	}
	return entries;
}

void requirePositive(const char* name, double value)
{
	if(!(value > 0.0) || !std::isfinite(value))
		throw cet::exception("Configuration")
		    << "STMDQMJsonProducer: " << name << " must be > 0 (got " << value << ")\n";
}

void requireNonNegative(const char* name, double value)
{
	if(!(value >= 0.0) || !std::isfinite(value))
		throw cet::exception("Configuration")
		    << "STMDQMJsonProducer: " << name << " must be >= 0 (got " << value << ")\n";
}
}  // namespace

void STMDQMJsonProducer::Counters::add(Counters const& o)
{
	events += o.events;
	ewtGaps += o.ewtGaps;
	ewtMissing += o.ewtMissing;
	ewtDuplicates += o.ewtDuplicates;
	ewtBackwards += o.ewtBackwards;
	dtcMismatches += o.dtcMismatches;
	adcMismatches += o.adcMismatches;
	maxDtcDeviation = std::max(maxDtcDeviation, o.maxDtcDeviation);
	maxAdcDeviation = std::max(maxAdcDeviation, o.maxAdcDeviation);
	cleanSteps += o.cleanSteps;
	sumDEWT += o.sumDEWT;
	sumDDTC += o.sumDDTC;
	sumDADC += o.sumDADC;
	headerErrors += o.headerErrors;
	badDataFlags += o.badDataFlags;
	missingFlags += o.missingFlags;
	rawLengthErrors += o.rawLengthErrors;
	rawPrescaled += o.rawPrescaled;
	zsPrescaled += o.zsPrescaled;
	pulses += o.pulses;
	zsRegions += o.zsRegions;
	zsSamples += o.zsSamples;
	onSpill += o.onSpill;
	spillTransitions += o.spillTransitions;
	ewtTransitionIssues += o.ewtTransitionIssues;
}

// Constructor
STMDQMJsonProducer::STMDQMJsonProducer(Parameters const& p)
    : art::EDAnalyzer(p), cfg_(p())
{
	requirePositive("statusInterval", cfg_.statusInterval());
	requirePositive("trendInterval", cfg_.trendInterval());
	requirePositive("adcSampleRate", cfg_.adcSampleRate());
	requirePositive("adcSamplesPerEWT", cfg_.adcSamplesPerEWT());
	requireNonNegative("rawLengthTolerance", cfg_.rawLengthTolerance());
	requirePositive("adcClockTicksPerEWT", cfg_.adcClockTicksPerEWT());
	requirePositive("dtcTicksPerEWT", cfg_.dtcTicksPerEWT());
	requireNonNegative("dtcTolerance", cfg_.dtcTolerance());
	requireNonNegative("adcTolerance", cfg_.adcTolerance());
	requireNonNegative("maxLostFraction", cfg_.maxLostFraction());
	requirePositive("maxClockDriftPpm", cfg_.maxClockDriftPpm());
	requireNonNegative("minPulseRate", cfg_.minPulseRate());
	requireNonNegative("maxPulseRate", cfg_.maxPulseRate());
	requirePositive("pulseRateWindowSeconds", cfg_.pulseRateWindowSeconds());
	if(cfg_.maxPulseRate() > 0.0 && cfg_.maxPulseRate() <= cfg_.minPulseRate())
		throw cet::exception("Configuration")
		    << "STMDQMJsonProducer: maxPulseRate must be above minPulseRate\n";
}

// Path of the live status json
std::string STMDQMJsonProducer::makeJsonPath(int ch) const
{ return cfg_.jsonBasePath() + "stm_" + detectorName(ch) + ".json"; }

// Path of the trend history json
std::string STMDQMJsonProducer::makeTrendPath(int ch) const
{ return cfg_.jsonBasePath() + "trends/stm_trend_" + detectorName(ch) + ".json"; }

// Path of the per-run alarm log
std::string STMDQMJsonProducer::makeLogPath(int ch, int run) const
{
	return cfg_.logBasePath() + "/logs/stm_alarm_log_" + detectorName(ch) + "_run_" +
	       std::to_string(run) + ".json";
}

STMDQMJsonProducer::Metrics STMDQMJsonProducer::computeMetrics(Counters const& c,
                                                               double seconds) const
{
	const double samples = cfg_.adcSamplesPerEWT();
	const double events  = static_cast<double>(c.events);
	Metrics      m;
	m.seconds   = seconds;
	m.eventRate = seconds > 0.0 ? events / seconds : 0.0;

	// Fraction of the event windows in the interval that never arrived.
	const double expectedWindows = events + static_cast<double>(c.ewtMissing);
	m.lostFraction =
	    expectedWindows > 0.0 ? static_cast<double>(c.ewtMissing) / expectedWindows : 0.0;
	m.liveFraction = c.events > 0 ? 1.0 - m.lostFraction : 0.0;

	if(c.cleanSteps > 0 && c.sumDEWT > 0.0)
	{
		m.dtcTicksPerEWT = c.sumDDTC / c.sumDEWT;
		m.adcTicksPerEWT = c.sumDADC / c.sumDEWT;
		// Measured samples per window: the ADC clock counts once per
		// adcSamplesPerEWT / adcClockTicksPerEWT (4) samples.
		m.adcSamplesPerEWT = m.adcTicksPerEWT * samples / cfg_.adcClockTicksPerEWT();
	}
	// Relative rate of the ADC and DTC clocks; 0 ppm when they keep the nominal
	// ratio. Summing over steps makes the per-step jitter cancel.
	if(c.cleanSteps >= kMinDriftSteps && c.sumDDTC > 0.0)
		m.clockDriftPpm = ((c.sumDADC / c.sumDDTC) /
		                       (cfg_.adcClockTicksPerEWT() / cfg_.dtcTicksPerEWT()) -
		                   1.0) *
		                  1.0e6;

	// Pulse rate per live second: each received window is samples/adcSampleRate long.
	m.liveSeconds = events * samples / cfg_.adcSampleRate();
	if(m.liveSeconds > 0.0)
		m.pulseRate = static_cast<double>(c.pulses) / m.liveSeconds;
	if(c.events > 0)
	{
		m.pulsesPerEvent    = static_cast<double>(c.pulses) / events;
		m.zsRegionsPerEvent = static_cast<double>(c.zsRegions) / events;
		m.zsOccupancy       = static_cast<double>(c.zsSamples) / (events * samples);
		m.onSpillFraction   = static_cast<double>(c.onSpill) / events;
	}
	return m;
}

// Add one closed interval to the pulse-rate sum; once it holds
// pulseRateWindowSeconds of live time, judge the rate and start a new sum.
void STMDQMJsonProducer::judgePulseRate(ChannelState&   s,
                                        Counters const& w,
                                        Metrics const&  m) const
{
	s.ratePulses += w.pulses;
	s.rateLiveSeconds += m.liveSeconds;
	if(s.rateLiveSeconds < cfg_.pulseRateWindowSeconds())
		return;
	const double rate    = static_cast<double>(s.ratePulses) / s.rateLiveSeconds;
	const double minRate = cfg_.minPulseRate(), maxRate = cfg_.maxPulseRate();
	s.pulseRateAlarm = (minRate > 0.0 && rate < minRate) || (maxRate > 0.0 && rate > maxRate);
	s.rateJudged        = true;
	s.judgedPulseRate   = rate;
	s.judgedLiveSeconds = s.rateLiveSeconds;
	s.ratePulses        = 0;
	s.rateLiveSeconds   = 0.0;
}

std::array<bool, STMDQMJsonProducer::kNumAlarms> STMDQMJsonProducer::evaluateAlarms(
    Counters const& c, Metrics const& m, bool pulseRateAlarm) const
{
	std::array<bool, kNumAlarms> a{};
	a[kHeaderError]      = c.headerErrors > 0;
	a[kEwtOrder]         = c.ewtDuplicates + c.ewtBackwards > 0;
	a[kEwtGap]           = m.lostFraction > cfg_.maxLostFraction();
	a[kDtcClock]         = c.dtcMismatches > 0;
	a[kAdcClock]         = c.adcMismatches > 0;
	a[kClockDrift]       = c.cleanSteps >= kMinDriftSteps &&
	                       std::abs(m.clockDriftPpm) > cfg_.maxClockDriftPpm();
	a[kDataFlag]         = c.badDataFlags + c.missingFlags > 0;
	a[kRawLength]        = c.rawLengthErrors > 0;
	// Judged over pulseRateWindowSeconds of live time (judgePulseRate).
	a[kPulseRate] = pulseRateAlarm;
	// Deliberately disabled: the spill flag is not yet used in the data. Once it
	// is, define and test a criterion (e.g. ewtTransitionIssues > 0).
	a[kTransition] = false;
	return a;
}

// Live status json for the web pages
void STMDQMJsonProducer::writeStatusJson(int                 ch,
                                         ChannelState const& s,
                                         Metrics const&      m,
                                         int                 run,
                                         int                 subrun,
                                         bool                onSpill,
                                         std::time_t         timestamp) const
{
	const Counters& w           = s.window;
	const Counters& r           = s.run;  // includes this interval
	const double    runExpected = static_cast<double>(r.events + r.ewtMissing);

	std::ostringstream out;
	out << std::setprecision(10);
	out << "{\n";
	out << "\"schema_version\":" << kStatusSchemaVersion << ",\n";
	out << "\"channel\":" << ch << ",\n";
	out << "\"detector\":\"" << detectorName(ch) << "\",\n";
	out << "\"run\":" << run << ",\n";
	out << "\"subrun\":" << subrun << ",\n";
	out << "\"timestamp\":" << timestamp << ",\n";
	out << "\"total_events\":" << s.totalEvents << ",\n";
	out << "\"stale\":" << jsonBool(s.stale) << ",\n";

	out << "\"alarms\":{";
	for(int i = 0; i < kNumAlarms; ++i)
		out << (i ? "," : "") << "\"" << kAlarmNames[i] << "\":" << jsonBool(s.alarms[i]);
	out << "},\n";

	// seconds = wall time covered by this interval, so rate = events / seconds.
	out << "\"window\":{\"events\":" << w.events << ",\"seconds\":" << Num{m.seconds}
	    << ",\"first_ewt\":" << s.firstEWT << ",\"last_ewt\":" << s.lastEWT
	    << ",\"event_rate_hz\":" << Num{m.eventRate}
	    << ",\"live_fraction\":" << Num{m.liveFraction}
	    << ",\"lost_fraction\":" << Num{m.lostFraction} << "},\n";

	out << "\"timing\":{\"ewt_gaps\":" << w.ewtGaps << ",\"ewt_missing\":" << w.ewtMissing
	    << ",\"ewt_duplicates\":" << w.ewtDuplicates
	    << ",\"ewt_backwards\":" << w.ewtBackwards
	    << ",\"dtc_mismatches\":" << w.dtcMismatches
	    << ",\"adc_mismatches\":" << w.adcMismatches
	    << ",\"max_dtc_deviation\":" << w.maxDtcDeviation
	    << ",\"max_adc_deviation\":" << w.maxAdcDeviation
	    << ",\"clean_steps\":" << w.cleanSteps
	    << ",\"dtc_ticks_per_ewt\":" << Num{m.dtcTicksPerEWT}
	    << ",\"adc_ticks_per_ewt\":" << Num{m.adcTicksPerEWT}
	    << ",\"adc_samples_per_ewt\":" << Num{m.adcSamplesPerEWT}
	    << ",\"clock_drift_ppm\":" << Num{m.clockDriftPpm}
	    << ",\"spill_transitions\":" << w.spillTransitions
	    << ",\"ewt_transition_issues\":" << w.ewtTransitionIssues << "},\n";

	out << "\"integrity\":{\"header_errors\":" << w.headerErrors
	    << ",\"bad_data_flags\":" << w.badDataFlags
	    << ",\"missing_flags\":" << w.missingFlags
	    << ",\"raw_length_errors\":" << w.rawLengthErrors
	    << ",\"raw_prescaled\":" << w.rawPrescaled
	    << ",\"zs_prescaled\":" << w.zsPrescaled << "},\n";

	out << "\"detector\":{\"pulses\":" << w.pulses
	    << ",\"pulse_rate_hz\":" << Num{m.pulseRate}
	    << ",\"pulses_per_event\":" << Num{m.pulsesPerEvent}
	    << ",\"zs_regions_per_event\":" << Num{m.zsRegionsPerEvent}
	    << ",\"zs_occupancy\":" << Num{m.zsOccupancy}
	    << ",\"live_seconds\":" << Num{m.liveSeconds};
	// Rate the pulse_rate_error alarm was last judged on; null before the first
	// pulseRateWindowSeconds of live time of the run.
	out << ",\"pulse_rate_judged_hz\":";
	if(s.rateJudged)
		out << Num{s.judgedPulseRate};
	else
		out << "null";
	out << ",\"pulse_rate_judged_live_s\":" << Num{s.judgedLiveSeconds} << "},\n";

	// "end" is the current spill flag (true = on spill), as read by the pages.
	out << "\"spill\":{\"end\":" << jsonBool(onSpill)
	    << ",\"on_fraction\":" << Num{m.onSpillFraction} << "},\n";

	out << "\"run_totals\":{\"events\":" << r.events << ",\"ewt_gaps\":" << r.ewtGaps
	    << ",\"ewt_missing\":" << r.ewtMissing
	    << ",\"ewt_duplicates\":" << r.ewtDuplicates
	    << ",\"ewt_backwards\":" << r.ewtBackwards
	    << ",\"dtc_mismatches\":" << r.dtcMismatches
	    << ",\"adc_mismatches\":" << r.adcMismatches
	    << ",\"max_dtc_deviation\":" << r.maxDtcDeviation
	    << ",\"max_adc_deviation\":" << r.maxAdcDeviation
	    << ",\"header_errors\":" << r.headerErrors
	    << ",\"bad_data_flags\":" << r.badDataFlags
	    << ",\"missing_flags\":" << r.missingFlags
	    << ",\"raw_length_errors\":" << r.rawLengthErrors << ",\"pulses\":" << r.pulses
	    << ",\"spill_transitions\":" << r.spillTransitions
	    << ",\"ewt_transition_issues\":" << r.ewtTransitionIssues << ",\"lost_fraction\":"
	    << Num{runExpected > 0.0 ? static_cast<double>(r.ewtMissing) / runExpected : 0.0}
	    << "},\n";

	// The configuration the alarms were evaluated with, for the pages.
	out << "\"config\":{\"status_interval_s\":" << cfg_.statusInterval()
	    << ",\"adc_samples_per_ewt\":" << cfg_.adcSamplesPerEWT()
	    << ",\"raw_length_tolerance\":" << cfg_.rawLengthTolerance()
	    << ",\"adc_clock_ticks_per_ewt\":" << cfg_.adcClockTicksPerEWT()
	    << ",\"dtc_ticks_per_ewt\":" << cfg_.dtcTicksPerEWT() << ",\"event_window_us\":"
	    << Num{1.0e6 * cfg_.adcSamplesPerEWT() / cfg_.adcSampleRate()}
	    << ",\"dtc_tolerance\":" << cfg_.dtcTolerance()
	    << ",\"adc_tolerance\":" << cfg_.adcTolerance()
	    << ",\"max_lost_fraction\":" << cfg_.maxLostFraction()
	    << ",\"max_clock_drift_ppm\":" << cfg_.maxClockDriftPpm()
	    << ",\"min_pulse_rate_hz\":" << cfg_.minPulseRate()
	    << ",\"max_pulse_rate_hz\":" << cfg_.maxPulseRate()
	    << ",\"pulse_rate_window_s\":" << cfg_.pulseRateWindowSeconds() << "}\n";
	out << "}\n";

	writeFileAtomically(makeJsonPath(ch), out.str());
}

// Append buffered alarm entries to the log of the run they belong to.
void STMDQMJsonProducer::flushAlarmLog(int ch, ChannelState& s) const
{
	if(s.alarmBuffer.empty() || s.lastRun < 0)
		return;

	const std::string        logPath = makeLogPath(ch, s.lastRun);
	std::vector<std::string> entries = readLogEntries(logPath);
	entries.insert(entries.end(), s.alarmBuffer.begin(), s.alarmBuffer.end());

	std::ostringstream log;
	log << "[\n";
	for(size_t i = 0; i < entries.size(); ++i)
	{
		log << entries[i];
		if(i != entries.size() - 1)
			log << ",";
		log << "\n";
	}
	log << "]\n";

	if(writeFileAtomically(logPath, log.str()))
	{
		s.alarmBuffer.clear();
		writeAlarmRunIndex(std::filesystem::path(logPath).parent_path(),
		                   detectorName(ch));
	}
	else if(s.alarmBuffer.size() > kMaxBufferedAlarms)
		s.alarmBuffer.erase(
		    s.alarmBuffer.begin(),
		    s.alarmBuffer.end() - static_cast<std::ptrdiff_t>(kMaxBufferedAlarms));
}

// End of a status interval: derive the metrics, evaluate the alarms, log any
// change of the active set, write the status and start a new interval.
void STMDQMJsonProducer::closeInterval(
    int ch, ChannelState& s, int run, int subrun, bool onSpill, TimePoint now)
{
	const double  seconds = std::chrono::duration<double>(now - s.lastWrite).count();
	const Metrics m       = computeMetrics(s.window, seconds);
	judgePulseRate(s, s.window, m);
	const auto alarms = evaluateAlarms(s.window, m, s.pulseRateAlarm);

	if(alarms != s.alarms)
	{
		const bool any = std::find(alarms.begin(), alarms.end(), true) != alarms.end();
		const Counters&    w = s.window;
		std::ostringstream entry;
		entry << std::setprecision(8);
		entry << "{\"timestamp\":" << std::time(nullptr) << ",\"channel\":" << ch
		      << ",\"run\":" << run << ",\"subrun\":" << subrun
		      << ",\"ewt\":" << s.lastEWT << ",\"on_spill\":" << jsonBool(onSpill) << ",";
		if(any)
		{
			entry << "\"alarms\":{";
			for(int i = 0; i < kNumAlarms; ++i)
				entry << (i ? "," : "") << "\"" << kAlarmNames[i]
				      << "\":" << jsonBool(alarms[i]);
			entry << "},";
		}
		else
		{
			entry << "\"cleared\":true,";
		}
		// The interval that changed the alarm state, for the log page.
		entry << "\"window\":{\"events\":" << w.events
		      << ",\"ewt_missing\":" << w.ewtMissing
		      << ",\"ewt_duplicates\":" << w.ewtDuplicates
		      << ",\"ewt_backwards\":" << w.ewtBackwards
		      << ",\"dtc_mismatches\":" << w.dtcMismatches
		      << ",\"adc_mismatches\":" << w.adcMismatches
		      << ",\"header_errors\":" << w.headerErrors
		      << ",\"data_flags\":" << w.badDataFlags + w.missingFlags
		      << ",\"raw_length_errors\":" << w.rawLengthErrors
		      << ",\"lost_fraction\":" << Num{m.lostFraction}
		      << ",\"clock_drift_ppm\":" << Num{m.clockDriftPpm}
		      << ",\"pulse_rate_hz\":" << Num{m.pulseRate}
		      << ",\"pulse_rate_judged_hz\":" << Num{s.judgedPulseRate}
		      << ",\"pulse_rate_judged_live_s\":" << Num{s.judgedLiveSeconds} << "}}";
		s.alarmBuffer.push_back(entry.str());
	}
	s.alarms = alarms;

	s.run.add(s.window);
	writeStatusJson(ch, s, m, run, subrun, onSpill, std::time(nullptr));
	flushAlarmLog(ch, s);  // rewrites the log only when there are new entries
	addTrendInterval(ch, s, run, subrun, seconds);

	s.window    = Counters{};
	s.firstEWT  = s.lastEWT;
	s.lastWrite = now;
}

// Debug dump of one RAW header: the header words, the fields decoded from them
// and the checks the producer applies. The sample data is not printed.
void STMDQMJsonProducer::dumpRawHeader(int                     ch,
                                       int                     index,
                                       art::Event const&       event,
                                       artdaq::Fragment const& container,
                                       size_t                  block,
                                       artdaq::Fragment const& inner,
                                       ChannelState const&     s) const
{
	mu2e::STMFragment stm(inner);
	const size_t      dataWords   = stm.dataWords();
	const size_t      headerWords = stm.headerWords();
	const bool        legacy      = stm.isLegacyHeader();
	const int16_t*    d           = stm.dataBegin();

	std::ostringstream o;
	o << "\n===== STMDQMJsonProducer: RAW header " << index << " of "
	  << cfg_.debugRawHeaders() << " for " << detectorName(ch) << " =====\n";
	o << "event      run " << event.run() << " subrun " << event.subRun() << " event "
	  << event.event() << "\n";
	o << "container  fragmentID " << container.fragmentID() << " seqID "
	  << container.sequenceID() << " type " << int(container.type()) << " block " << block
	  << "\n";
	o << "fragment   fragmentID (dataset) " << inner.fragmentID() << " seqID "
	  << inner.sequenceID() << " type " << int(inner.type()) << " timestamp "
	  << inner.timestamp() << " dataSizeBytes " << inner.dataSizeBytes() << "\n";
	o << "header     " << (legacy ? "LEGACY 22-word" : "21-word") << ", version "
	  << stm.headerVersion() << ", " << headerWords << " words expected, " << dataWords
	  << " data words in fragment\n";

	if(dataWords < headerWords)
	{
		o << "ERROR      fragment shorter than the header: nothing decoded\n";
		std::cout << o.str() << std::flush;
		return;
	}

	o << "  word  hex     dec     field\n";
	for(size_t w = 0; w < headerWords; ++w)
	{
		const uint16_t v = static_cast<uint16_t>(d[w]);
		o << "  " << std::setw(4) << w << "  0x" << std::hex << std::setw(4)
		  << std::setfill('0') << v << std::dec << std::setfill(' ') << "  "
		  << std::setw(6) << v << "  " << rawHeaderWordName(w, legacy) << "\n";
	}

	const bool     anchors = stm.hasValidAnchors();
	const uint64_t ewt     = stm.eventWindowTag();
	const uint64_t dtc     = stm.dtcClock();
	const uint64_t adc     = stm.adcClock();
	const uint16_t rawLen  = stm.rawLength();
	const int64_t  samples = cfg_.adcSamplesPerEWT();
	const int64_t  rawTol  = cfg_.rawLengthTolerance();
	const bool     rawLenOk =
	    rawLen == 0 || std::abs(static_cast<int64_t>(rawLen) - samples) <= rawTol;

	o << "decoded\n";
	o << "  anchors valid   " << jsonBool(anchors) << "\n";
	o << "  channel         " << stm.channel() << "\n";
	o << "  EWT             " << ewt << "\n";
	o << "  DTC clock       " << dtc << "\n";
	o << "  ADC clock       " << adc << "\n";
	o << "  spill / subrun  " << jsonBool(stm.spillFlag()) << " / "
	  << jsonBool(stm.subrunFlag()) << "\n";
	o << "  badData         " << jsonBool(stm.badData()) << "\n";
	o << "  missing         " << jsonBool(stm.missing()) << "\n";
	o << "  raw prescaled   " << jsonBool(stm.rawPrescaled());
	if(legacy)
		o << " (value " << int(stm.rawPrescaleValue()) << ")";
	o << "\n  zs prescaled    " << jsonBool(stm.zsPrescaled());
	if(legacy)
		o << " (value " << int(stm.zsPrescaleValue()) << ")";
	o << "\n  raw length      " << rawLen << "\n";
	o << "  zs regions      " << stm.zsRegions() << "\n";
	o << "  zs length       " << stm.zsLength() << "\n";
	o << "  pulses (PH)     " << stm.phCount() << "\n";

	o << "checks\n";
	if(!anchors)
		o << "  ANCHORS BAD: counted as a header error, nothing else is read\n";
	o << "  raw length      " << (rawLenOk ? "OK" : "MISMATCH") << " (expect 0 or "
	  << samples << " +- " << rawTol << ")\n";
	const size_t available = dataWords - headerWords;
	o << "  sample words    " << available << " after the header"
	  << (rawLen != 0 && available < rawLen ? "  ** fewer than raw length **" : "")
	  << "\n";

	if(s.initialized && anchors)
	{
		const int64_t dEWT = static_cast<int64_t>(ewt - s.prevEWT);
		const int64_t dDTC = static_cast<int64_t>(dtc - s.prevDTC);
		const int64_t dADC = static_cast<int64_t>(adc - s.prevADC);
		const int64_t expDTC =
		    std::llround(static_cast<double>(dEWT) * cfg_.dtcTicksPerEWT());
		const int64_t expADC =
		    std::llround(static_cast<double>(dEWT) * cfg_.adcClockTicksPerEWT());
		o << "  vs previous     dEWT " << dEWT << (dEWT == 1 ? " (OK)" : " (not 1)")
		  << "\n";
		o << "                  dDTC " << dDTC << " expect " << expDTC << " +- "
		  << cfg_.dtcTolerance()
		  << (std::abs(dDTC - expDTC) <= cfg_.dtcTolerance() ? " (OK)" : " (MISMATCH)")
		  << "\n";
		o << "                  dADC " << dADC << " expect " << expADC << " +- "
		  << cfg_.adcTolerance()
		  << (std::abs(dADC - expADC) <= cfg_.adcTolerance() ? " (OK)" : " (MISMATCH)")
		  << "\n";
		if(dDTC != 0)
			o << "                  dADC/dDTC " << static_cast<double>(dADC) / dDTC
			  << " expect " << cfg_.adcClockTicksPerEWT() / cfg_.dtcTicksPerEWT() << "\n";
	}
	else
		o << "  vs previous     (no previous valid header for this detector)\n";

	o << "==========================================================\n";
	std::cout << o.str() << std::flush;
}

// Analyze
void STMDQMJsonProducer::analyze(art::Event const& event)
{
	const int run    = static_cast<int>(event.run());
	const int subrun = static_cast<int>(event.subRun());

	auto handle = event.getValidHandle<std::vector<artdaq::Fragment>>(cfg_.moduleTag());

	const int64_t samples  = cfg_.adcSamplesPerEWT();
	const int64_t rawTol   = cfg_.rawLengthTolerance();
	const double  ticks    = cfg_.dtcTicksPerEWT();
	const double  adcTicks = cfg_.adcClockTicksPerEWT();
	const int64_t dtcTol   = cfg_.dtcTolerance();
	const int64_t adcTol   = cfg_.adcTolerance();
	const double  interval = cfg_.statusInterval();

	for(const auto& frag : *handle)
	{
		if(frag.type() != artdaq::Fragment::ContainerFragmentType)
			continue;

		artdaq::ContainerFragment cont(frag);

		for(size_t i = 0; i < cont.block_count(); ++i)
		{
			auto inner = cont.at(i);
			if(inner->fragmentID() == kEndOfSubRunFragmentID)
				continue;

			mu2e::STMFragment stm(*inner);

			// Only RAW headers carry the clocks and counts monitored here.
			if(!stm.isRaw())
				continue;

			int ch = -1;
			if(stm.isHPGe())
				ch = 0;
			else if(stm.isLaBr())
				ch = 1;
			if(ch < 0)
				continue;  // unknown detector: do not create an "unknown" channel

			auto&           s   = channels_[ch];
			const TimePoint now = clock_();

			// New run: write out the previous run's pending alarms, then start
			// from a clean state so the clock jump across the run boundary is
			// not counted and the totals are per run.
			if(s.lastRun != run)
			{
				flushAlarmLog(ch, s);
				s              = ChannelState{};
				s.lastRun      = run;
				s.lastWrite    = now;
				s.lastDataTime = now;
			}

			// Debug: header of the first debugRawHeaders RAW fragments per detector,
			// printed before this header updates the previous-header state.
			int& dumped = rawHeadersDumped_[ch];
			if(dumped < cfg_.debugRawHeaders())
				dumpRawHeader(ch, ++dumped, event, frag, i, *inner, s);

			Counters& w = s.window;

			// A header without both anchor words is corrupt or truncated: count it
			// and read nothing else from it.
			if(!stm.hasValidAnchors())
			{
				++w.headerErrors;
			}
			else
			{
				const uint64_t ewt     = stm.eventWindowTag();
				const uint64_t dtc     = stm.dtcClock();
				const uint64_t adc     = stm.adcClock();
				const bool     onSpill = stm.spillFlag();

				if(w.events == 0)
					s.firstEWT = ewt;
				++w.events;
				++s.totalEvents;
				s.lastEWT = ewt;

				// Per-header content
				w.badDataFlags += stm.badData() ? 1 : 0;
				w.missingFlags += stm.missing() ? 1 : 0;
				w.rawPrescaled += stm.rawPrescaled() ? 1 : 0;
				w.zsPrescaled += stm.zsPrescaled() ? 1 : 0;
				// Raw length is 0 when no raw samples are sent, otherwise one full
				// window: nominally adcSamplesPerEWT, one ADC clock tick (4 samples)
				// more when the free-running ADC clock slips against the DTC clock.
				const uint16_t rawLength = stm.rawLength();
				if(rawLength != 0 &&
				   std::abs(static_cast<int64_t>(rawLength) - samples) > rawTol)
					++w.rawLengthErrors;
				w.pulses += stm.phCount();
				w.zsRegions += stm.zsRegions();
				w.zsSamples += stm.zsLength();
				w.onSpill += onSpill ? 1 : 0;

				if(s.initialized)
				{
					// Signed differences: unsigned subtraction would wrap when a
					// counter goes backwards.
					const int64_t dEWT = static_cast<int64_t>(ewt - s.prevEWT);
					const int64_t dDTC = static_cast<int64_t>(dtc - s.prevDTC);
					const int64_t dADC = static_cast<int64_t>(adc - s.prevADC);

					if(dEWT == 0)
						++w.ewtDuplicates;
					else if(dEWT < 0)
						++w.ewtBackwards;
					else
					{
						if(dEWT > 1)
						{
							++w.ewtGaps;
							w.ewtMissing += static_cast<uint64_t>(dEWT - 1);
						}
						// Both clocks run continuously, also over missing windows.
						const int64_t dtcDev =
						    dDTC - static_cast<int64_t>(
						               std::llround(static_cast<double>(dEWT) * ticks));
						const int64_t adcDev =
						    dADC - static_cast<int64_t>(std::llround(
						               static_cast<double>(dEWT) * adcTicks));
						const int64_t absDtc = std::abs(dtcDev);
						const int64_t absAdc = std::abs(adcDev);
						w.maxDtcDeviation    = std::max(w.maxDtcDeviation, absDtc);
						w.maxAdcDeviation    = std::max(w.maxAdcDeviation, absAdc);
						const bool dtcOk     = absDtc <= dtcTol;
						const bool adcOk     = absAdc <= adcTol;
						if(!dtcOk)
							++w.dtcMismatches;
						if(!adcOk)
							++w.adcMismatches;
						if(dtcOk && adcOk)
						{
							++w.cleanSteps;
							w.sumDEWT += static_cast<double>(dEWT);
							w.sumDDTC += static_cast<double>(dDTC);
							w.sumDADC += static_cast<double>(dADC);
						}
					}

					if(onSpill != s.prevSpill)
					{
						++w.spillTransitions;
						if(dEWT != 1)
							++w.ewtTransitionIssues;
					}

					// Stale: the same header over and over.
					if(ewt != s.prevEWT)
					{
						s.lastDataTime = now;
						s.repeatedEWT  = 0;
						s.stale        = false;
					}
					else if(++s.repeatedEWT > kStaleRepeats)
					{
						s.stale = true;
					}
				}
				else
				{
					s.initialized  = true;
					s.lastDataTime = now;
				}

				if(std::chrono::duration<double>(now - s.lastDataTime).count() >
				   kStaleSeconds)
					s.stale = true;

				s.prevEWT   = ewt;
				s.prevDTC   = dtc;
				s.prevADC   = adc;
				s.prevSpill = onSpill;
			}

			if(std::chrono::duration<double>(now - s.lastWrite).count() > interval)
				closeInterval(ch, s, run, subrun, s.prevSpill, now);
		}
	}
}

// Add a closed status interval to the current trend bin; when the bin spans
// trendInterval, turn it into a trend point and rewrite the trend file. The
// metrics are recomputed from the summed counters (not averaged), so rates and
// fractions are exact over the bin. The history restarts with each run.
void STMDQMJsonProducer::addTrendInterval(
    int ch, ChannelState& s, int run, int subrun, double seconds) const
{
	s.trendBin.add(s.window);
	s.trendSeconds += seconds;
	if(s.trendSeconds < cfg_.trendInterval())
		return;

	const Metrics m = computeMetrics(s.trendBin, s.trendSeconds);
	TrendPoint    p;
	p.timestamp     = std::time(nullptr);
	p.subrun        = subrun;
	p.eventRate     = m.eventRate;
	p.lostFraction  = m.lostFraction;
	p.pulseRate     = m.pulseRate;
	p.ewtMissing    = s.trendBin.ewtMissing;
	p.dtcMismatches = s.trendBin.dtcMismatches;
	p.adcMismatches = s.trendBin.adcMismatches;
	// computeMetrics leaves the drift at 0 without enough clean steps: plot a gap
	p.driftValid    = s.trendBin.cleanSteps >= kMinDriftSteps && s.trendBin.sumDDTC > 0.0;
	p.clockDriftPpm = m.clockDriftPpm;

	s.trend.push_back(p);
	while(s.trend.size() > std::max<size_t>(1, cfg_.trendPoints()))
		s.trend.pop_front();
	s.trendBin     = Counters{};
	s.trendSeconds = 0.0;
	writeTrendJson(ch, s, run);
}

// trends/stm_trend_<detector>.json: one array per quantity (column layout keeps
// the file small), oldest point first. drift is null where it was not measured.
void STMDQMJsonProducer::writeTrendJson(int ch, ChannelState const& s, int run) const
{
	std::ostringstream out;
	out << std::setprecision(8);
	out << "{\"schema_version\":1,\"detector\":\"" << detectorName(ch)
	    << "\",\"run\":" << run << ",\"trend_interval_s\":" << cfg_.trendInterval()
	    << ",\"max_points\":" << cfg_.trendPoints();
	auto column = [&](const char* name, auto value) {
		out << ",\n\"" << name << "\":[";
		for(size_t i = 0; i < s.trend.size(); ++i)
		{
			out << (i ? "," : "");
			value(s.trend[i]);
		}
		out << "]";
	};
	column("timestamp", [&](TrendPoint const& p) { out << p.timestamp; });
	column("subrun", [&](TrendPoint const& p) { out << p.subrun; });
	column("event_rate_hz", [&](TrendPoint const& p) { out << Num{p.eventRate}; });
	column("lost_fraction", [&](TrendPoint const& p) { out << Num{p.lostFraction}; });
	column("ewt_missing", [&](TrendPoint const& p) { out << p.ewtMissing; });
	column("dtc_mismatches", [&](TrendPoint const& p) { out << p.dtcMismatches; });
	column("adc_mismatches", [&](TrendPoint const& p) { out << p.adcMismatches; });
	column("clock_drift_ppm", [&](TrendPoint const& p) {
		if(p.driftValid)
			out << Num{p.clockDriftPpm};
		else
			out << "null";
	});
	column("pulse_rate_hz", [&](TrendPoint const& p) { out << Num{p.pulseRate}; });
	out << "\n}\n";
	writeFileAtomically(makeTrendPath(ch), out.str());
}

// Do not lose alarms raised after the last status write.
void STMDQMJsonProducer::endJob()
{
	for(auto& [ch, s] : channels_)
		flushAlarmLog(ch, s);
}

DEFINE_ART_MODULE(ots::STMDQMJsonProducer)
