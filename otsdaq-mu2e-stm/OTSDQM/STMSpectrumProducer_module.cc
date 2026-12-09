#include <algorithm>
#include <array>
#include <artdaq-core/Data/ContainerFragment.hh>
#include <artdaq-core/Data/Fragment.hh>
#include <cmath>
#include <complex>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <numeric>
#include <sstream>
#include <string>
#include <utility>
#include <vector>
#include "STMSpectrumProducer.hh"
#include "art/Framework/Core/ModuleMacros.h"
#include "art/Framework/Principal/Event.h"
#include "artdaq-core-mu2e/Overlays/STMFragment.hh"
#include "cetlib_except/exception.h"

using namespace ots;

namespace
{
constexpr double kPeakSearchWindowKeV = 80.0;
// Local background: bins within this many sigma (+1 bin) of the line being fitted,
// or kGlobalExclusionSigma of any other beam line, are left out of the fit.
constexpr double kLocalExclusionSigma  = 4.0;
constexpr double kGlobalExclusionSigma = 6.0;
constexpr int    kMinLocalFitBins      = 10;
constexpr double kPi          = 3.14159265358979323846;  // M_PI is not standard C++
constexpr double kFwhmToSigma = 2.354820045030949;       // 2*sqrt(2*ln 2)
constexpr int    kEndOfSubRunFragmentID = 4;

// Quick function for finding the detector
int detectorChannel(mu2e::STMFragment const& stm)
{
	if(stm.isHPGe())
	{
		return 0;
	}
	if(stm.isLaBr())
	{
		return 1;
	}
	return -1;
}

// Quick function for setting the detector name based on RAW header
const char* detectorName(int ch)
{
	if(ch == 0)
	{
		return "hpge";
	}
	return "labr";
}

void writeJsonBoolean(std::ostream& out, bool value)
{ out << (value ? "true" : "false"); }

// JSON has no inf/NaN literals: write non-finite values as 0 so the file stays parseable.
void writeJsonNumber(std::ostream& out, double value)
{
	if(std::isfinite(value))
	{
		out << value;
	}
	else
	{
		out << 0.0;
	}
}

void writeJsonNumberOrZero(std::ostream& out, bool hasValue, double value)
{ writeJsonNumber(out, hasValue ? value : 0.0); }

// Clamp a double into [lo, hi] before converting, so huge or NaN values cannot
// overflow the int conversion (which is undefined behaviour).
int clampToInt(double x, int lo, int hi)
{
	if(std::isnan(x) || x <= static_cast<double>(lo))
	{
		return lo;
	}
	if(x >= static_cast<double>(hi))
	{
		return hi;
	}
	return static_cast<int>(x);
}

// Convert E->ADC for histogram line search
double expectedADC(double energy, double a, double b) { return (energy - b) / a; }

double binCenter(size_t bin, double binWidth)
{ return (static_cast<double>(bin) + 0.5) * binWidth; }

// Fraction of a unit-area Gaussian (centre c, width sigma, ADC units) that falls
// in histogram bin `bin`. Integrating over the bin matters when the line is
// narrower than a bin (HPGe: sigma ~0.5 ADC with 3-ADC bins).
double binFraction(int bin, double binWidth, double c, double sigma)
{
	const double lo = bin * binWidth, hi = lo + binWidth;
	const double scale = 1.0 / (std::sqrt(2.0) * sigma);
	return 0.5 * (std::erf((hi - c) * scale) - std::erf((lo - c) * scale));
}

using LineSpec = ots::STMSpectrumProducer::LineSpec;

// Line sets, one per LineMode. The snapshot code addresses lines by slot:
//   kIdxNorm1, kIdxNorm2: normalization lines, they also validate the calibration
//   kIdxCheck:            calibration check only, never contributes to normalization
constexpr size_t   kIdxNorm1 = 0, kIdxCheck = 1, kIdxNorm2 = 2, kNumLines = 3;
constexpr LineSpec kBeamLines[kNumLines] = {
    {"Mu2e_347", 347.0}, {"Mu2e_844", 844.0}, {"Mu2e_1809", 1809.0}};
constexpr LineSpec kSourceLines[kNumLines] = {
    {"Cs137_662", 661.657}, {"Co60_1332", 1332.492}, {"Eu152_344", 344.2785}};
static_assert(kBeamLines[kIdxNorm1].energy == 347.0, "kBeamLines order changed");
static_assert(kBeamLines[kIdxCheck].energy == 844.0, "kBeamLines order changed");
static_assert(kBeamLines[kIdxNorm2].energy == 1809.0, "kBeamLines order changed");
// Strong source lines that are not fitted but must stay out of the background fits.
constexpr double kSourceOtherLines[] = {1173.228,  // Co-60
                                        121.7817,
                                        244.6974,
                                        778.9045,
                                        964.057,
                                        1085.837,
                                        1112.076,
                                        1408.013};  // Eu-152

// Integer keV label of a line for JSON keys, e.g. 661.657 -> "662".
std::string keVLabel(double energy) { return std::to_string(std::lround(energy)); }

// Non-negative weighted least squares for counts ~ constant + amplitude * shape.
// If the unconstrained solution has a negative component, the optimum lies on a
// boundary: take the better of the constant-only and amplitude-only solutions.
struct LinearFit
{
	double constant  = 0.0;
	double amplitude = 0.0;
};

LinearFit solveConstantPlusShape(const std::vector<double>& counts,
                                 const std::vector<double>& shape,
                                 const std::vector<double>& weights)
{
	double sw = 0.0, ss = 0.0, sss = 0.0, sy = 0.0, ssy = 0.0;
	for(size_t k = 0; k < counts.size(); ++k)
	{
		const double w = weights[k];
		sw += w;
		ss += w * shape[k];
		sss += w * shape[k] * shape[k];
		sy += w * counts[k];
		ssy += w * shape[k] * counts[k];
	}

	const double determinant = sw * sss - ss * ss;
	if(std::abs(determinant) > 1e-12 * std::max(1e-300, sw * sss))
	{
		LinearFit full;
		full.constant  = (sy * sss - ssy * ss) / determinant;
		full.amplitude = (ssy * sw - sy * ss) / determinant;
		if(full.constant >= 0.0 && full.amplitude >= 0.0)
		{
			return full;
		}
	}

	LinearFit constantOnly;
	constantOnly.constant = sw > 0.0 ? std::max(0.0, sy / sw) : 0.0;
	LinearFit shapeOnly;
	shapeOnly.amplitude = sss > 0.0 ? std::max(0.0, ssy / sss) : 0.0;

	auto weightedSSE = [&](LinearFit const& f) {
		double sse = 0.0;
		for(size_t k = 0; k < counts.size(); ++k)
		{
			const double d = counts[k] - f.constant - f.amplitude * shape[k];
			sse += weights[k] * d * d;
		}
		return sse;
	};
	return weightedSSE(constantOnly) <= weightedSSE(shapeOnly) ? constantOnly : shapeOnly;
}

// Inverse of a small N x N matrix by Gauss-Jordan elimination with partial
// pivoting; false if it is (numerically) singular.
template<int N>
bool invertMatrix(const double m[N][N], double inv[N][N])
{
	double a[N][2 * N];
	double scale = 0.0;
	for(int i = 0; i < N; ++i)
	{
		for(int j = 0; j < N; ++j)
		{
			a[i][j]     = m[i][j];
			a[i][N + j] = (i == j) ? 1.0 : 0.0;
			scale       = std::max(scale, std::abs(m[i][j]));
		}
	}
	if(!(scale > 0.0) || !std::isfinite(scale))
	{
		return false;
	}
	for(int col = 0; col < N; ++col)
	{
		int pivot = col;
		for(int row = col + 1; row < N; ++row)
		{
			if(std::abs(a[row][col]) > std::abs(a[pivot][col]))
				pivot = row;
		}
		if(std::abs(a[pivot][col]) <= 1e-13 * scale)
		{
			return false;
		}
		if(pivot != col)
		{
			for(int j = 0; j < 2 * N; ++j)
				std::swap(a[pivot][j], a[col][j]);
		}
		const double d = a[col][col];
		for(int j = 0; j < 2 * N; ++j)
			a[col][j] /= d;
		for(int row = 0; row < N; ++row)
		{
			if(row == col)
				continue;
			const double f = a[row][col];
			for(int j = 0; j < 2 * N; ++j)
				a[row][j] -= f * a[col][j];
		}
	}
	for(int i = 0; i < N; ++i)
		for(int j = 0; j < N; ++j)
			inv[i][j] = a[i][N + j];
	return true;
}

// ---------------------------------------------------------------------------
// FFT. The residual power spectrum is computed at every subrun boundary inside
// analyze(), so it must be O(N log N): a direct DFT costs ~0.15 s at 10k bins.
// ---------------------------------------------------------------------------
using Complex = std::complex<double>;

// In-place iterative radix-2 FFT; a.size() must be a power of two.
void fftRadix2(std::vector<Complex>& a, bool inverse)
{
	const size_t n = a.size();
	for(size_t i = 1, j = 0; i < n; ++i)
	{
		size_t bit = n >> 1;
		for(; j & bit; bit >>= 1)
		{
			j ^= bit;
		}
		j ^= bit;
		if(i < j)
		{
			std::swap(a[i], a[j]);
		}
	}
	for(size_t len = 2; len <= n; len <<= 1)
	{
		const double  angle = (inverse ? 2.0 : -2.0) * kPi / static_cast<double>(len);
		const Complex wLen(std::cos(angle), std::sin(angle));
		for(size_t i = 0; i < n; i += len)
		{
			Complex w(1.0, 0.0);
			for(size_t j = 0; j < len / 2; ++j)
			{
				const Complex u    = a[i + j];
				const Complex v    = a[i + j + len / 2] * w;
				a[i + j]           = u + v;
				a[i + j + len / 2] = u - v;
				w *= wLen;
			}
		}
	}
	if(inverse)
	{
		for(auto& x : a)
		{
			x /= static_cast<double>(n);
		}
	}
}

// |X[k]|^2 for k < x.size()/2, with X[k] = sum_n x[n] exp(-2*pi*i*k*n/N).
// Any N is supported: powers of two go straight to radix-2, other lengths use
// Bluestein's chirp-z transform (three power-of-two FFTs of length >= 2N-1).
std::vector<double> powerSpectrum(const std::vector<double>& x)
{
	const size_t        n = x.size();
	std::vector<double> power(n / 2, 0.0);
	if(n < 2)
	{
		return power;
	}

	std::vector<Complex> spectrum;
	if((n & (n - 1)) == 0)
	{
		spectrum.assign(x.begin(), x.end());
		fftRadix2(spectrum, false);
	}
	else
	{
		size_t m = 1;
		while(m < 2 * n - 1)
		{
			m <<= 1;
		}
		// chirp[k] = exp(-i*pi*k^2/N); k^2 is reduced mod 2N to keep the angle accurate.
		std::vector<Complex> chirp(n);
		for(size_t k = 0; k < n; ++k)
		{
			const double angle =
			    kPi * static_cast<double>((k * k) % (2 * n)) / static_cast<double>(n);
			chirp[k] = Complex(std::cos(angle), -std::sin(angle));
		}
		std::vector<Complex> a(m, Complex(0.0, 0.0)), b(m, Complex(0.0, 0.0));
		for(size_t k = 0; k < n; ++k)
		{
			a[k] = x[k] * chirp[k];
		}
		b[0] = std::conj(chirp[0]);
		for(size_t k = 1; k < n; ++k)
		{
			b[k] = b[m - k] = std::conj(chirp[k]);
		}
		fftRadix2(a, false);
		fftRadix2(b, false);
		for(size_t k = 0; k < m; ++k)
		{
			a[k] *= b[k];
		}
		fftRadix2(a, true);
		spectrum.resize(n);
		for(size_t k = 0; k < n; ++k)
		{
			spectrum[k] = chirp[k] * a[k];
		}
	}

	for(size_t k = 0; k < n / 2; ++k)
	{
		power[k] = std::norm(spectrum[k]);
	}
	return power;
}

void requireInRange(const char* name, double value, double lo, double hi)
{
	if(!std::isfinite(value) || value <= lo || value > hi)
	{
		throw cet::exception("Configuration")
		    << "STMSpectrumProducer: " << name << " = " << value << " must be in (" << lo
		    << ", " << hi << "]\n";
	}
}

// Digits-only name part, e.g. "1000" from "run_1000" with prefix "run_"; -1 if
// the name does not match <prefix><digits><suffix>.
long long numberedName(const std::string& name,
                       const std::string& prefix,
                       const std::string& suffix)
{
	if(name.size() <= prefix.size() + suffix.size() || name.rfind(prefix, 0) != 0 ||
	   name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0)
		return -1;
	const std::string digits =
	    name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
	if(digits.empty() || digits.size() > 18 ||
	   digits.find_first_not_of("0123456789") != std::string::npos)
		return -1;
	return std::stoll(digits);
}

// Write <detectorDirectory>/index.json: the runs with snapshots (newest first,
// at most kMaxIndexedRuns) and each run's completed subruns (ascending), so the
// Spectrum and Normalization pages can offer earlier runs and subruns (the web
// server cannot list directories).
//   {"runs":[{"run":1001,"subruns":[1,2,3]},{"run":1000,"subruns":[1,2]}]}
constexpr size_t kMaxIndexedRuns = 100;

void writeSnapshotIndex(const std::filesystem::path& detectorDirectory)
{
	std::error_code                                          ec;
	std::vector<std::pair<long long, std::filesystem::path>> runDirs;
	for(const auto& entry : std::filesystem::directory_iterator(detectorDirectory, ec))
	{
		if(!entry.is_directory(ec))
			continue;
		const long long run = numberedName(entry.path().filename().string(), "run_", "");
		if(run >= 0)
			runDirs.emplace_back(run, entry.path());
	}
	if(ec)
		return;

	std::sort(runDirs.begin(), runDirs.end(), [](const auto& a, const auto& b) {
		return a.first > b.first;
	});
	if(runDirs.size() > kMaxIndexedRuns)
		runDirs.resize(kMaxIndexedRuns);

	std::ostringstream out;
	out << "{\"runs\":[";
	bool firstRun = true;
	for(const auto& [run, dir] : runDirs)
	{
		std::vector<long long> subruns;
		std::error_code        subEc;
		for(const auto& file : std::filesystem::directory_iterator(dir, subEc))
		{
			const long long subrun =
			    numberedName(file.path().filename().string(), "subrun_", ".json");
			if(subrun >= 0)
				subruns.push_back(subrun);
		}
		if(subEc || subruns.empty())
			continue;
		std::sort(subruns.begin(), subruns.end());

		out << (firstRun ? "" : ",") << "{\"run\":" << run << ",\"subruns\":[";
		for(size_t i = 0; i < subruns.size(); ++i)
			out << (i ? "," : "") << subruns[i];
		out << "]}";
		firstRun = false;
	}
	out << "]}\n";

	const std::filesystem::path indexPath = detectorDirectory / "index.json";
	const std::filesystem::path indexTmp  = indexPath.string() + ".tmp";
	{
		std::ofstream file(indexTmp.string(), std::ios::out | std::ios::trunc);
		if(!file)
			return;
		file << out.str();
		file.close();
		if(!file)
		{
			std::remove(indexTmp.string().c_str());
			return;
		}
	}
	if(std::rename(indexTmp.string().c_str(), indexPath.string().c_str()) != 0)
		std::remove(indexTmp.string().c_str());
}
}  // namespace

// C'tor
STMSpectrumProducer::STMSpectrumProducer(Parameters const& p)
    : art::EDAnalyzer(p)
    , cfg_(p())
    , mode_(static_cast<LineMode>(cfg_.mode()))
    , lines_(kBeamLines)
{
	switch(mode_)
	{
	case LineMode::BEAM:
		lines_               = kBeamLines;
		normYield_[0]        = cfg_.yield347();
		normEfficiency_[0]   = cfg_.efficiency347();
		normYield_[1]        = cfg_.yield1809();
		normEfficiency_[1]   = cfg_.efficiency1809();
		acceptance_          = cfg_.geometricAcceptance();
		algorithmEfficiency_ = cfg_.algorithmEfficiency();
		pileupCorrection_    = cfg_.pileupCorrection();
		break;
	case LineMode::SOURCE:
		lines_             = kSourceLines;
		normYield_[0]      = cfg_.yieldCs137();
		normEfficiency_[0] = cfg_.efficiencyCs137();
		normYield_[1]      = cfg_.yieldEu152();
		normEfficiency_[1] = cfg_.efficiencyEu152();
		// The source sits in front of the detector: no acceptance, algorithm or
		// pileup correction (acceptance_ etc. stay 1).
		excludedEnergies_.assign(std::begin(kSourceOtherLines),
		                         std::end(kSourceOtherLines));
		break;
	default:
		throw cet::exception("Configuration")
		    << "STMSpectrumProducer: mode = " << cfg_.mode()
		    << " is not a LineMode (0 = BEAM, 1 = SOURCE)\n";
	}
	for(size_t i = 0; i < kNumLines; ++i)
		excludedEnergies_.push_back(lines_[i].energy);

	if(cfg_.adcMax() <= 0 || cfg_.adcPerBin() <= 0)
	{
		throw cet::exception("Configuration")
		    << "STMSpectrumProducer: adcMax and adcPerBin must be positive\n";
	}
	if(!std::isfinite(cfg_.calibrationA()) || cfg_.calibrationA() == 0.0 ||
	   !std::isfinite(cfg_.calibrationB()))
	{
		throw cet::exception("Configuration")
		    << "STMSpectrumProducer: calibrationA must be finite and non-zero, "
		       "calibrationB finite\n";
	}
	constexpr double kInf = std::numeric_limits<double>::max();
	for(const auto& [name, value] :
	    {std::pair<const char*, double>{"hpgeResolutionNoise",
	                                    cfg_.hpgeResolutionNoise()},
	     {"hpgeResolutionStat", cfg_.hpgeResolutionStat()},
	     {"hpgeResolutionDrift", cfg_.hpgeResolutionDrift()},
	     {"labrResolutionNoise", cfg_.labrResolutionNoise()},
	     {"labrResolutionStat", cfg_.labrResolutionStat()},
	     {"labrResolutionDrift", cfg_.labrResolutionDrift()}})
	{
		if(!std::isfinite(value) || value < 0.0)
		{
			throw cet::exception("Configuration")
			    << "STMSpectrumProducer: " << name << " = " << value
			    << " must be finite and >= 0\n";
		}
	}
	if(cfg_.hpgeResolutionNoise() + cfg_.hpgeResolutionStat() +
	           cfg_.hpgeResolutionDrift() <=
	       0.0 ||
	   cfg_.labrResolutionNoise() + cfg_.labrResolutionStat() +
	           cfg_.labrResolutionDrift() <=
	       0.0)
	{
		throw cet::exception("Configuration")
		    << "STMSpectrumProducer: each detector needs a non-zero resolution\n";
	}
	requireInRange("integrationSigma", cfg_.integrationSigma(), 0.0, kInf);
	requireInRange("geometricAcceptance", cfg_.geometricAcceptance(), 0.0, 1.0);
	requireInRange("algorithmEfficiency", cfg_.algorithmEfficiency(), 0.0, 1.0);
	requireInRange("pileupCorrection", cfg_.pileupCorrection(), 0.0, kInf);
	requireInRange("yield347", cfg_.yield347(), 0.0, 1.0);
	requireInRange("yield1809", cfg_.yield1809(), 0.0, 1.0);
	requireInRange("efficiency347", cfg_.efficiency347(), 0.0, 1.0);
	requireInRange("efficiency1809", cfg_.efficiency1809(), 0.0, 1.0);
	requireInRange("yieldCs137", cfg_.yieldCs137(), 0.0, 1.0);
	requireInRange("yieldEu152", cfg_.yieldEu152(), 0.0, 1.0);
	requireInRange("efficiencyCs137", cfg_.efficiencyCs137(), 0.0, 1.0);
	requireInRange("efficiencyEu152", cfg_.efficiencyEu152(), 0.0, 1.0);

	const int    adcMax    = cfg_.adcMax();
	const int    adcPerBin = cfg_.adcPerBin();
	const size_t nBins     = static_cast<size_t>((adcMax + adcPerBin - 1) / adcPerBin);
	for(auto& c : channels_)
	{
		c.runHist.assign(nBins, 0);
		c.subrunHist.assign(nBins, 0);
	}
}

const char* STMSpectrumProducer::modeName() const
{ return mode_ == LineMode::SOURCE ? "SOURCE" : "BEAM"; }

// Resolution parameters of the detector being analysed (activeChannel_).
STMSpectrumProducer::Resolution STMSpectrumProducer::resolution() const
{
	Resolution r;
	if(activeChannel_ == 1)
	{
		r.noise = cfg_.labrResolutionNoise();
		r.stat  = cfg_.labrResolutionStat();
		r.drift = cfg_.labrResolutionDrift();
	}
	else
	{
		r.noise = cfg_.hpgeResolutionNoise();
		r.stat  = cfg_.hpgeResolutionStat();
		r.drift = cfg_.hpgeResolutionDrift();
	}
	return r;
}

// FWHM[keV] = sqrt(noise^2 + stat^2 * E + (drift * E)^2)
double STMSpectrumProducer::fwhmKeV(double energy) const
{
	const Resolution r = resolution();
	const double     e = std::max(0.0, energy);
	return std::sqrt(r.noise * r.noise + r.stat * r.stat * e +
	                 (r.drift * e) * (r.drift * e));
}

// Expected detector peak sigma in ADC units (binning is handled by binFraction).
double STMSpectrumProducer::expectedSigmaADC(double energy, double a) const
{ return fwhmKeV(energy) / kFwhmToSigma / std::abs(a); }

// Set output json
std::string STMSpectrumProducer::outputPath(int ch, int run, int subrun) const
{
	std::ostringstream filename;
	filename << "subrun_" << std::setw(4) << std::setfill('0') << subrun << ".json";
	const std::filesystem::path path = std::filesystem::path(cfg_.jsonBasePath()) /
	                                   "normalization" / detectorName(ch) /
	                                   ("run_" + std::to_string(run)) / filename.str();
	return path.string();
}

// Fit the global bremsstrahlung continuum (see BackgroundFit in the header)
// to the bins above backgroundFitMinEnergy, excluding the regions around the
// Mu2e beam lines. For fixed (b1, b2) the model is linear in (amplitude,
// constant), solved by iteratively reweighted least squares (Poisson maximum
// likelihood); (b1, b2) minimise the Poisson deviance, first on a grid, then by
// Nelder-Mead. b2 is parametrised so that exp(b1 * E) + b2 > 0 on the whole
// histogram.
STMSpectrumProducer::BackgroundFit STMSpectrumProducer::fitGlobalBackground(
    const std::vector<uint64_t>& h, double a, double b) const
{
	BackgroundFit result;
	const size_t  nBins = h.size();
	result.model.assign(nBins, 0.0);

	if(nBins == 0 || !std::isfinite(a) || !std::isfinite(b) || a == 0.0)
	{
		return result;
	}

	const double binWidth = cfg_.adcPerBin();
	const double adcMax   = cfg_.adcMax();

	// Filled continuous-ADC range of each bin: height 0 is not histogrammed and
	// heights >= adcMax are overflow.
	std::vector<double> lo(nBins), hi(nBins), fill(nBins);
	for(size_t i = 0; i < nBins; ++i)
	{
		lo[i]   = std::max(1.0, static_cast<double>(i) * binWidth);
		hi[i]   = std::min(adcMax, static_cast<double>(i + 1) * binWidth);
		fill[i] = std::max(0.0, hi[i] - lo[i]) / binWidth;
	}
	const double eLowMeV = std::min(a * 1.0 + b, a * adcMax + b) / 1000.0;

	// Fit bins: full bins above the threshold, outside 6 sigma (+1 bin, for lines
	// narrower than a bin) of every beam line.
	std::vector<size_t> fitBins;
	fitBins.reserve(nBins);
	for(size_t i = 0; i < nBins; ++i)
	{
		const double adc = binCenter(i, binWidth);
		if(fill[i] < 1.0 ||
		   std::min(a * lo[i] + b, a * hi[i] + b) < cfg_.backgroundFitMinEnergy())
		{
			continue;
		}
		bool insidePeakRegion = false;
		for(const double energy : excludedEnergies_)
		{
			if(std::abs(adc - expectedADC(energy, a, b)) <
			   6.0 * expectedSigmaADC(energy, a) + binWidth)
			{
				insidePeakRegion = true;
				break;
			}
		}
		if(!insidePeakRegion)
		{
			fitBins.push_back(i);
		}
	}

	// Too few fit bins: constant background from the median.
	if(fitBins.size() < 10)
	{
		std::vector<double> values;
		for(size_t bin : fitBins)
		{
			values.push_back(static_cast<double>(h[bin]));
		}
		if(values.empty())
		{
			for(uint64_t value : h)
			{
				values.push_back(static_cast<double>(value));
			}
		}
		if(!values.empty())
		{
			auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
			std::nth_element(values.begin(), middle, values.end());
			result.constant = *middle;
		}
		for(size_t i = 0; i < nBins; ++i)
		{
			result.model[i] = result.constant * fill[i];
		}
		return result;
	}

	// Bin-averaged shape (Simpson's rule over the filled range).
	auto shapeAt = [&](size_t i, double b1, double b2) {
		auto f = [&](double adc) {
			return 1.0 / (std::exp(b1 * (a * adc + b) / 1000.0) + b2);
		};
		return (f(lo[i]) + 4.0 * f(0.5 * (lo[i] + hi[i])) + f(hi[i])) / 6.0;
	};
	auto toB = [&](double q0, double q1, double& b1, double& b2) {
		b1 = std::exp(q0);
		b2 = std::exp(q1) - std::exp(b1 * eLowMeV);
	};

	const size_t        nFit = fitBins.size();
	std::vector<double> counts(nFit), shape(nFit), weights(nFit);
	for(size_t k = 0; k < nFit; ++k)
	{
		counts[k] = static_cast<double>(h[fitBins[k]]);
	}

	struct Evaluation
	{
		double    deviance = std::numeric_limits<double>::infinity();
		LinearFit linear;
	};
	auto evaluate = [&](double q0, double q1) {
		Evaluation e;
		double     b1 = 0.0, b2 = 0.0;
		toB(q0, q1, b1, b2);
		for(size_t k = 0; k < nFit; ++k)
		{
			shape[k] = shapeAt(fitBins[k], b1, b2);
			if(!std::isfinite(shape[k]))
			{
				return e;
			}
		}
		// Neyman weights to start, then Pearson weights (1/model), which
		// converge to the Poisson maximum likelihood.
		for(size_t k = 0; k < nFit; ++k)
		{
			weights[k] = 1.0 / std::max(1.0, counts[k]);
		}
		for(int pass = 0; pass < 4; ++pass)
		{
			e.linear = solveConstantPlusShape(counts, shape, weights);
			for(size_t k = 0; k < nFit; ++k)
			{
				weights[k] =
				    1.0 /
				    std::max(1.0, e.linear.constant + e.linear.amplitude * shape[k]);
			}
		}
		double deviance = 0.0;
		for(size_t k = 0; k < nFit; ++k)
		{
			const double mu =
			    std::max(1e-9, e.linear.constant + e.linear.amplitude * shape[k]);
			deviance += mu - counts[k];
			if(counts[k] > 0.0)
			{
				deviance += counts[k] * std::log(counts[k] / mu);
			}
		}
		e.deviance = std::isfinite(deviance) ? 2.0 * deviance : e.deviance;
		return e;
	};

	// Grid: b1 in [0.1, 30] /MeV, exp(q1) in [1e-4, 30].
	constexpr int kGrid = 16;
	const double  q0Lo = std::log(0.1), q0Hi = std::log(30.0);
	const double  q1Lo = std::log(1e-4), q1Hi = std::log(30.0);
	double        bestQ0 = q0Lo, bestQ1 = q1Lo,
	              bestDeviance = std::numeric_limits<double>::infinity();
	for(int i = 0; i < kGrid; ++i)
	{
		for(int j = 0; j < kGrid; ++j)
		{
			const double q0 = q0Lo + (q0Hi - q0Lo) * i / (kGrid - 1);
			const double q1 = q1Lo + (q1Hi - q1Lo) * j / (kGrid - 1);
			const double d  = evaluate(q0, q1).deviance;
			if(d < bestDeviance)
			{
				bestDeviance = d;
				bestQ0       = q0;
				bestQ1       = q1;
			}
		}
	}
	if(!std::isfinite(bestDeviance))
	{
		return result;
	}

	// Nelder-Mead from the best grid point.
	std::array<std::array<double, 3>, 3> simplex = {{{bestQ0, bestQ1, bestDeviance},
	                                                 {bestQ0 + 0.2, bestQ1, 0.0},
	                                                 {bestQ0, bestQ1 + 0.5, 0.0}}};
	for(int v = 1; v < 3; ++v)
	{
		simplex[v][2] = evaluate(simplex[v][0], simplex[v][1]).deviance;
	}
	auto byDeviance = [](auto const& x, auto const& y) { return x[2] < y[2]; };
	bool converged  = false;
	for(int iteration = 0; iteration < 300; ++iteration)
	{
		std::sort(simplex.begin(), simplex.end(), byDeviance);
		if(std::abs(simplex[2][2] - simplex[0][2]) < 1e-6 &&
		   std::abs(simplex[2][0] - simplex[0][0]) +
		           std::abs(simplex[2][1] - simplex[0][1]) <
		       1e-6)
		{
			converged = true;
			break;
		}
		const double c0   = 0.5 * (simplex[0][0] + simplex[1][0]);
		const double c1   = 0.5 * (simplex[0][1] + simplex[1][1]);
		auto         try_ = [&](double t) {
			const double x = c0 + t * (simplex[2][0] - c0),
			             y = c1 + t * (simplex[2][1] - c1);
			return std::array<double, 3>{x, y, evaluate(x, y).deviance};
		};
		const auto reflected = try_(-1.0);
		if(reflected[2] < simplex[0][2])
		{
			const auto expanded = try_(-2.0);
			simplex[2]          = expanded[2] < reflected[2] ? expanded : reflected;
		}
		else if(reflected[2] < simplex[1][2])
		{
			simplex[2] = reflected;
		}
		else
		{
			const auto contracted = reflected[2] < simplex[2][2] ? try_(-0.5) : try_(0.5);
			if(contracted[2] < std::min(reflected[2], simplex[2][2]))
			{
				simplex[2] = contracted;
			}
			else
			{
				for(int v = 1; v < 3; ++v)
				{
					simplex[v][0] = 0.5 * (simplex[0][0] + simplex[v][0]);
					simplex[v][1] = 0.5 * (simplex[0][1] + simplex[v][1]);
					simplex[v][2] = evaluate(simplex[v][0], simplex[v][1]).deviance;
				}
			}
		}
	}
	std::sort(simplex.begin(), simplex.end(), byDeviance);

	double b1 = 0.0, b2 = 0.0;
	toB(simplex[0][0], simplex[0][1], b1, b2);
	const Evaluation best = evaluate(simplex[0][0], simplex[0][1]);

	result.amplitude = best.linear.amplitude;
	result.constant  = best.linear.constant;
	result.b1PerMeV  = b1;
	result.b2        = b2;
	result.converged = converged;
	result.nFitBins  = static_cast<int>(nFit);
	result.fitMinKeV = std::min(a * lo[fitBins.front()] + b, a * hi[fitBins.back()] + b);
	result.fitMaxKeV = std::max(a * lo[fitBins.front()] + b, a * hi[fitBins.back()] + b);

	double chi2 = 0.0;
	for(size_t k = 0; k < nFit; ++k)
	{
		const double mu = std::max(1.0, result.constant + result.amplitude * shape[k]);
		chi2 += (counts[k] - mu) * (counts[k] - mu) / mu;
	}
	result.chi2Ndf = chi2 / static_cast<double>(nFit - 4);  // nFit >= 10

	for(size_t i = 0; i < nBins; ++i)
	{
		result.model[i] = std::max(
		    0.0, fill[i] * (result.amplitude * shapeAt(i, b1, b2) + result.constant));
	}
	return result;
}

// Fit the background around one beam line (see LocalBackground in the header).
// The region covers everything the peak scan in findPeak can reach. Weighted
// linear least squares, Neyman weights then Pearson weights as for the global fit.
STMSpectrumProducer::LocalBackground STMSpectrumProducer::fitLocalBackground(
    const std::vector<uint64_t>& h,
    double                       energy,
    double                       a,
    double                       b,
    BackgroundFit const&         global) const
{
	LocalBackground r;
	const int       nBins = static_cast<int>(h.size());
	const double    w     = cfg_.adcPerBin();
	const double    mean  = expectedADC(energy, a, b);
	const double    sigma = expectedSigmaADC(energy, a);
	if(nBins == 0 || global.model.size() != h.size() || a == 0.0 ||
	   !std::isfinite(mean) || !std::isfinite(sigma) || sigma <= 0.0)
	{
		return r;
	}

	// Same reach as the scan in findPeak (search window + fit window), plus a bin.
	const double searchHalf = std::max(kPeakSearchWindowKeV / std::abs(a), 4.0 * sigma);
	const double fitHalf    = std::max(4.0 * sigma, 8.0 * w);
	const double half       = searchHalf + fitHalf + w;
	const int    lo         = clampToInt(std::floor((mean - half) / w), 0, nBins - 1);
	const int    hi         = clampToInt(std::ceil((mean + half) / w), 0, nBins - 1);
	if(hi <= lo)
	{
		return r;
	}
	const int n     = hi - lo + 1;
	r.firstBin      = lo;
	r.lastBin       = hi;
	r.centreADC     = mean;
	r.halfWidthADC  = half;
	constexpr int K = LocalBackground::kParameters;
	r.basis.assign(K * static_cast<size_t>(n), 0.0);
	r.model.assign(static_cast<size_t>(n), 0.0);

	std::vector<char> use(static_cast<size_t>(n), 1);
	for(int i = 0; i < n; ++i)
	{
		const double x  = binCenter(static_cast<size_t>(lo + i), w);
		const double t  = (x - mean) / half;
		double       gt = std::max(1.0, global.model[lo + i]);
		for(int k = 0; k < K; ++k, gt *= t)
			r.basis[K * i + k] = gt;
		for(const double lineEnergy : excludedEnergies_)
		{
			const double k =
			    (lineEnergy == energy) ? kLocalExclusionSigma : kGlobalExclusionSigma;
			if(std::abs(x - expectedADC(lineEnergy, a, b)) <
			   k * expectedSigmaADC(lineEnergy, a) + w)
			{
				use[i] = 0;
				break;
			}
		}
		r.nFitBins += use[i];
	}
	if(r.nFitBins < kMinLocalFitBins)
	{
		return r;
	}

	// Normal equations with weights 1/variance(i).
	double m[K][K], v[K];
	auto   normalEquations = [&](auto variance) {
		for(int j = 0; j < K; ++j)
		{
			v[j] = 0.0;
			for(int k = 0; k < K; ++k)
				m[j][k] = 0.0;
		}
		for(int i = 0; i < n; ++i)
		{
			if(!use[i])
				continue;
			const double  wt = 1.0 / variance(i);
			const double  y  = static_cast<double>(h[lo + i]);
			const double* f  = &r.basis[K * i];
			for(int j = 0; j < K; ++j)
			{
				v[j] += wt * f[j] * y;
				for(int k = 0; k < K; ++k)
					m[j][k] += wt * f[j] * f[k];
			}
		}
	};
	auto evaluate = [&](int i) {
		double value = 0.0;
		for(int k = 0; k < K; ++k)
			value += r.basis[K * i + k] * r.p[k];
		return value;
	};
	auto observedVariance = [&](int i) {
		return std::max(1.0, static_cast<double>(h[lo + i]));
	};
	auto modelVariance = [&](int i) { return std::max(1.0, evaluate(i)); };

	double inv[K][K];
	for(int pass = 0; pass < 2; ++pass)
	{
		if(pass == 0)
			normalEquations(observedVariance);
		else
			normalEquations(modelVariance);
		if(!invertMatrix<K>(m, inv))
		{
			return r;
		}
		for(int j = 0; j < K; ++j)
		{
			r.p[j] = 0.0;
			for(int k = 0; k < K; ++k)
				r.p[j] += inv[j][k] * v[k];
		}
	}
	// Covariance of the parameters, with the final model as the variance.
	normalEquations(modelVariance);
	if(!invertMatrix<K>(m, r.cov))
	{
		return r;
	}

	double chi2 = 0.0;
	for(int i = 0; i < n; ++i)
	{
		const double value = evaluate(i);
		r.model[i]         = std::max(0.0, value);
		if(use[i])
		{
			const double expected = std::max(1.0, value);
			const double d        = static_cast<double>(h[lo + i]) - expected;
			chi2 += d * d / expected;
		}
	}
	r.chi2Ndf = chi2 / static_cast<double>(r.nFitBins - K);
	r.valid   = std::isfinite(r.chi2Ndf);
	return r;
}

// Fit a local Gaussian to a beam line on top of the background model
// (the global continuum with the line's local background substituted around it).
// The Gaussian width is fixed by the detector resolution (fwhmKeV), not floated; the
// free parameters are the centroid (scanned) and the area (linear). The model is
// integrated over each bin, so lines narrower than a bin are handled correctly.
STMSpectrumProducer::PeakFit STMSpectrumProducer::findPeak(
    const std::vector<uint64_t>& h,
    double                       energy,
    const std::string&           name,
    double                       a,
    double                       b,
    BackgroundFit const&         background) const
{
	PeakFit p;
	p.name                = name;
	p.energy              = energy;
	p.mean                = expectedADC(energy, a, b);
	p.sigma               = expectedSigmaADC(energy, a);
	const double binWidth = cfg_.adcPerBin();

	const uint64_t totalHistogramCounts =
	    std::accumulate(h.begin(), h.end(), uint64_t(0));
	if(h.empty() || totalHistogramCounts == 0)
	{
		p.status = "NO_DATA";
		return p;
	}
	if(background.model.size() != h.size() || !std::isfinite(p.mean) ||
	   !std::isfinite(p.sigma) || p.sigma <= 0.0 || a == 0.0)
	{
		p.status = "FIT_FAILED";
		return p;
	}

	const int    lastBin    = static_cast<int>(h.size()) - 1;
	const double searchHalf = std::max(kPeakSearchWindowKeV / std::abs(a), 4.0 * p.sigma);
	const int lo = clampToInt(std::floor((p.mean - searchHalf) / binWidth), 0, lastBin);
	const int hi = clampToInt(std::ceil((p.mean + searchHalf) / binWidth), 0, lastBin);
	if(hi <= lo)
	{
		p.status = "FIT_FAILED";
		return p;
	}
	const double minimumCentroid = (lo + 0.5) * binWidth;
	const double maximumCentroid = (hi + 0.5) * binWidth;
	const double fitHalf         = std::max(4.0 * p.sigma, 8.0 * binWidth);

	// Each trial centroid has its own window, so the raw chi2 of different windows
	// cannot be compared (a pure-background window always "wins"). Choose the
	// centroid with the largest chi2 improvement from adding the peak, measured
	// within its own window: a likelihood-ratio test.
	double bestImprovement = -std::numeric_limits<double>::infinity();
	double bestChi2        = std::numeric_limits<double>::infinity();
	double bestMean = p.mean, bestArea = 0.0;
	int    bestFitLo = 0, bestFitHi = -1;

	// Step the centroid by at most sigma/4 (and at least 160 steps), so narrow
	// HPGe lines are not quantised coarsely.
	const int kScanSteps =
	    clampToInt(std::ceil(2.0 * searchHalf / (0.25 * p.sigma)), 160, 20000);
	std::vector<double> shape;
	// chi2 improvement at every scanned centroid (NaN = step skipped), for the
	// profile-likelihood centroid error below.
	std::vector<double> scanImprovement(static_cast<size_t>(kScanSteps) + 1,
	                                    std::numeric_limits<double>::quiet_NaN());
	int                 bestStep = -1;
	for(int step = 0; step <= kScanSteps; ++step)
	{
		const double centroid =
		    p.mean - searchHalf + 2.0 * searchHalf * step / kScanSteps;
		if(centroid < minimumCentroid || centroid > maximumCentroid)
		{
			continue;
		}

		// The fit window follows the trial centroid. A window fixed on the expected
		// position would let a far-off centroid "fit" with only its tail inside the
		// window, which blows up the amplitude.
		const int fitLo =
		    clampToInt(std::floor((centroid - fitHalf) / binWidth), 0, lastBin);
		const int fitHi =
		    clampToInt(std::ceil((centroid + fitHalf) / binWidth), 0, lastBin);
		if(fitHi - fitLo + 1 < 3)
		{
			continue;
		}

		shape.resize(static_cast<size_t>(fitHi - fitLo + 1));
		for(int i = fitLo; i <= fitHi; ++i)
		{
			shape[i - fitLo] = binFraction(i, binWidth, centroid, p.sigma);
		}

		// Weighted linear fit of the area to the signed excess (h - background).
		// Pass 1 uses background-only variance, pass 2 the full model variance.
		double area = 0.0;
		for(int pass = 0; pass < 2; ++pass)
		{
			double numerator = 0.0, denominator = 0.0;
			for(int i = fitLo; i <= fitHi; ++i)
			{
				const double g        = shape[i - fitLo];
				const double variance = std::max(1.0, background.model[i] + area * g);
				numerator +=
				    g * (static_cast<double>(h[i]) - background.model[i]) / variance;
				denominator += g * g / variance;
			}
			area = denominator > 0.0 ? std::max(0.0, numerator / denominator) : 0.0;
		}

		double chi2Peak = 0.0, chi2Background = 0.0;
		for(int i = fitLo; i <= fitHi; ++i)
		{
			const double observed = static_cast<double>(h[i]);
			const double expectedPeak =
			    std::max(1.0, background.model[i] + area * shape[i - fitLo]);
			const double expectedBackground = std::max(1.0, background.model[i]);
			chi2Peak +=
			    (observed - expectedPeak) * (observed - expectedPeak) / expectedPeak;
			chi2Background += (observed - expectedBackground) *
			                  (observed - expectedBackground) / expectedBackground;
		}
		const double improvement                   = chi2Background - chi2Peak;
		scanImprovement[static_cast<size_t>(step)] = improvement;
		if(improvement > bestImprovement)
		{
			bestStep        = step;
			bestImprovement = improvement;
			bestChi2        = chi2Peak;
			bestMean        = centroid;
			bestArea        = area;
			bestFitLo       = fitLo;
			bestFitHi       = fitHi;
		}
	}

	if(!std::isfinite(bestChi2) || bestFitHi < bestFitLo)
	{
		p.status = "FIT_FAILED";
		return p;
	}

	// Significance from the likelihood ratio of "background + peak" vs
	// "background only" in the best window: sqrt(delta chi2) for the one added
	// amplitude. Unlike summing counts over the whole fit window, this does not
	// dilute a line much narrower than the window (HPGe: ~2 bins of >= 16).
	const double significance = std::sqrt(std::max(0.0, bestImprovement));
	const double area         = bestArea;
	if(area < 20.0 || significance < cfg_.significanceThreshold())
	{
		p.status = "INSUFFICIENT_DATA";
		return p;
	}

	const int ndf = std::max(1, (bestFitHi - bestFitLo + 1) - 2);  // centroid + amplitude
	p.mean        = bestMean;
	// Peak height of the unbinned Gaussian, in counts per bin.
	p.amplitude = area * binWidth / (std::sqrt(2.0 * kPi) * p.sigma);
	p.area      = area;
	// Centroid error from the scan: half-width of the region around the best
	// centroid where the chi2 improvement stays within 1 of its maximum. Unlike
	// sigma/sqrt(area), this includes the background and the binning, which
	// dominate for HPGe lines narrower than a bin.
	{
		const double stepADC = 2.0 * searchHalf / kScanSteps;
		const double limit   = bestImprovement - 1.0;
		int          left = bestStep, right = bestStep;
		while(left > 0 && std::isfinite(scanImprovement[left - 1]) &&
		      scanImprovement[left - 1] >= limit)
		{
			--left;
		}
		while(right < kScanSteps && std::isfinite(scanImprovement[right + 1]) &&
		      scanImprovement[right + 1] >= limit)
		{
			++right;
		}
		p.centroidError = std::max(0.5 * (right - left) * stepADC, 0.5 * stepADC);
	}
	p.chi2    = bestChi2;
	p.chi2Ndf = bestChi2 / ndf;
	p.found   = true;
	p.status  = "SUCCESS";
	return p;
}

// Integrate the region around a found line peak and subtract the background under it.
STMSpectrumProducer::LineResult STMSpectrumProducer::integrateLine(
    const std::vector<uint64_t>& h,
    PeakFit const&               fit,
    LocalBackground const&       local) const
{
	LineResult r;
	r.fit    = fit;
	r.status = fit.status;
	if(!fit.found || fit.sigma <= 0.0 || h.empty())
	{
		return r;
	}

	const double binWidth = cfg_.adcPerBin();
	const int    nBins    = static_cast<int>(h.size());
	const double k        = cfg_.integrationSigma();

	// Every bin that overlaps mean +- k*sigma is included, so a line narrower than
	// a bin is never cut off.
	const int low =
	    clampToInt(std::floor((fit.mean - k * fit.sigma) / binWidth), 0, nBins);
	const int high =
	    clampToInt(std::floor((fit.mean + k * fit.sigma) / binWidth), -1, nBins - 1);
	if(high < low)
	{
		r.status = "FIT_FAILED";
		return r;
	}
	r.lowBin  = low;
	r.highBin = high;
	for(int i = low; i <= high; ++i)
	{
		r.gross += static_cast<double>(h[i]);
	}

	// Preferred: the background under the integration bins from the local fit,
	// whose uncertainty comes from the fit covariance. Using the fit instead of a
	// few sideband bins removes the curvature bias of a flat sideband average on
	// the steep continuum and gives a smaller error for wide (LaBr) lines.
	if(local.valid && low >= local.firstBin && high <= local.lastBin)
	{
		constexpr int K      = LocalBackground::kParameters;
		double        sum[K] = {};
		for(int i = low; i <= high; ++i)
		{
			const int j = i - local.firstBin;
			r.background += local.model[j];
			for(int p = 0; p < K; ++p)
				sum[p] += local.basis[K * j + p];
		}
		double variance = 0.0;
		for(int p = 0; p < K; ++p)
			for(int q = 0; q < K; ++q)
				variance += sum[p] * local.cov[p][q] * sum[q];
		r.backgroundMethod = "local_fit";
		r.net              = std::max(0.0, r.gross - r.background);
		r.netError         = std::sqrt(std::max(1.0, r.gross + std::max(0.0, variance)));
		r.significance     = r.net / r.netError;
		r.significant      = r.significance >= cfg_.significanceThreshold();
		r.status           = r.significant ? "SUCCESS" : "BELOW_SIGNIFICANCE";
		return r;
	}

	// Fallback (no usable local fit): sidebands start at least 3 sigma from the centroid so that a small
	// integrationSigma does not put them on the peak tails.
	const double sideInner = std::max(k, 3.0) * fit.sigma;
	// At least 4 bins per side keeps the background estimate usable for narrow lines.
	const int sideWidth =
	    std::max(4, clampToInt(std::ceil(fit.sigma / binWidth), 1, nBins));

	// Sideband bins lie entirely outside mean +- sideInner.
	const int leftEnd = std::min(
	    low, clampToInt(std::floor((fit.mean - sideInner) / binWidth), 0, nBins));
	const int leftStart  = std::max(0, leftEnd - sideWidth);
	const int rightStart = std::max(
	    high + 1,
	    clampToInt(std::floor((fit.mean + sideInner) / binWidth) + 1.0, 0, nBins));
	const int rightEnd = std::min(nBins, rightStart + sideWidth);

	std::vector<double> sides;
	for(int i = leftStart; i < leftEnd; ++i)
	{
		sides.push_back(static_cast<double>(h[i]));
	}
	for(int i = rightStart; i < rightEnd; ++i)
	{
		sides.push_back(static_cast<double>(h[i]));
	}

	const double integrationBinCount = static_cast<double>(high - low + 1);
	double       sideMean            = 0.0;
	double       backgroundVariance  = 0.0;
	if(!sides.empty())
	{
		sideMean = std::accumulate(sides.begin(), sides.end(), 0.0) /
		           static_cast<double>(sides.size());
		// Poisson uncertainty of the sideband-derived background estimate.
		backgroundVariance = integrationBinCount * integrationBinCount * sideMean /
		                     static_cast<double>(sides.size());
	}
	r.backgroundMethod = "sideband";
	r.background       = sideMean * integrationBinCount;
	r.net              = std::max(0.0, r.gross - r.background);
	r.netError         = std::sqrt(std::max(1.0, r.gross + backgroundVariance));
	r.significance     = r.net / r.netError;
	r.significant      = r.significance >= cfg_.significanceThreshold();
	r.status           = r.significant ? "SUCCESS" : "BELOW_SIGNIFICANCE";
	return r;
}

// SOURCE mode: there is no bremsstrahlung continuum, so no global background is
// fitted. Each line is fitted on its own window instead:
//   model(bin) = area * g(bin; centroid, sigma) + p0 + p1 * t,  t = (adc - centroid) / halfWidth
// g is the bin-integrated Gaussian with the width fixed by the detector resolution.
// The centroid is found in two scans. Stage 1 (coarse, as in findPeak) moves the
// window with the trial centroid to locate the line. Stage 2 freezes the window
// (its bins, exclusions and slope choice) around that result and rescans the
// centroid finely within +-2 sigma, so every trial is compared on the same bins;
// a moving window changes which bins enter the chi2 and biases the centroid.
// At each trial centroid (area, p0, p1) is a weighted linear least-squares fit
// (pass 1 observed variance, pass 2 model variance). Bins within kLocalExclusionSigma of the other known source lines (e.g.
// Co-60 1173 keV, other Eu-152 lines) are left out of the window; when that leaves
// fewer than 3 bins on one side of the peak (beyond 3 sigma) the slope cannot be
// constrained and a constant background is fitted instead. The linear part is returned as the
// line's LocalBackground (basis 1, t), so integrateLine and the GUI fit overlay use
// it unchanged.
STMSpectrumProducer::LineResult STMSpectrumProducer::fitSourceLine(
    const std::vector<uint64_t>& h, LineSpec const& spec, double a, double b) const
{
	PeakFit p;
	p.name                   = spec.name;
	p.energy                 = spec.energy;
	p.mean                   = expectedADC(spec.energy, a, b);
	p.sigma                  = expectedSigmaADC(spec.energy, a);
	const double    binWidth = cfg_.adcPerBin();
	LocalBackground local;

	const uint64_t totalHistogramCounts =
	    std::accumulate(h.begin(), h.end(), uint64_t(0));
	if(h.empty() || totalHistogramCounts == 0)
	{
		p.status = "NO_DATA";
		return integrateLine(h, p, local);
	}
	if(!std::isfinite(p.mean) || !std::isfinite(p.sigma) || p.sigma <= 0.0 || a == 0.0)
	{
		p.status = "FIT_FAILED";
		return integrateLine(h, p, local);
	}

	const int    lastBin    = static_cast<int>(h.size()) - 1;
	const double searchHalf = std::max(kPeakSearchWindowKeV / std::abs(a), 4.0 * p.sigma);
	const int lo = clampToInt(std::floor((p.mean - searchHalf) / binWidth), 0, lastBin);
	const int hi = clampToInt(std::ceil((p.mean + searchHalf) / binWidth), 0, lastBin);
	if(hi <= lo)
	{
		p.status = "FIT_FAILED";
		return integrateLine(h, p, local);
	}
	const double minimumCentroid = (lo + 0.5) * binWidth;
	const double maximumCentroid = (hi + 0.5) * binWidth;
	// Wide enough for sidebands from about 3 to 6 sigma on each side of the peak.
	const double fitHalf = std::max(6.0 * p.sigma, 10.0 * binWidth);

	// One window fit at a trial centroid. withPeak = false fits the background only.
	struct WindowFit
	{
		bool   ok = false, slope = true;
		int    fitLo = 0, fitHi = -1, nUsed = 0;
		double area = 0.0, p0 = 0.0, p1 = 0.0, chi2 = 0.0;
		double cov[3][3] = {};  // (area, p0, p1); (p0, p1) only for the background fit
	};
	std::vector<double> shape;
	std::vector<char>   use;
	// fixedLo/fixedHi >= 0 freeze the window; fixedSlope >= 0 freezes the slope choice.
	auto fitWindow = [&](double centroid,
	                     bool   withPeak,
	                     int    fixedLo    = -1,
	                     int    fixedHi    = -1,
	                     int    fixedSlope = -1) {
		WindowFit f;
		f.fitLo =
		    fixedLo >= 0
		        ? fixedLo
		        : clampToInt(std::floor((centroid - fitHalf) / binWidth), 0, lastBin);
		f.fitHi =
		    fixedHi >= 0
		        ? fixedHi
		        : clampToInt(std::ceil((centroid + fitHalf) / binWidth), 0, lastBin);
		const int n = f.fitHi - f.fitLo + 1;
		shape.assign(static_cast<size_t>(std::max(n, 0)), 0.0);
		use.assign(static_cast<size_t>(std::max(n, 0)), 1);
		for(int i = 0; i < n; ++i)
		{
			const int    bin = f.fitLo + i;
			const double x   = binCenter(static_cast<size_t>(bin), binWidth);
			shape[i]         = binFraction(bin, binWidth, centroid, p.sigma);
			for(const double other : excludedEnergies_)
			{
				if(other != spec.energy &&
				   std::abs(x - expectedADC(other, a, b)) <
				       kLocalExclusionSigma * expectedSigmaADC(other, a) + binWidth)
				{
					use[i] = 0;
					break;
				}
			}
			f.nUsed += use[i];
		}
		// Sideband bins (beyond 3 sigma) on each side decide whether a slope is fitted.
		int nLeft = 0, nRight = 0;
		for(int i = 0; i < n; ++i)
		{
			const double x = binCenter(static_cast<size_t>(f.fitLo + i), binWidth);
			if(use[i] && x < centroid - 3.0 * p.sigma)
				++nLeft;
			if(use[i] && x > centroid + 3.0 * p.sigma)
				++nRight;
		}
		f.slope        = fixedSlope >= 0 ? fixedSlope == 1 : (nLeft >= 3 && nRight >= 3);
		const int nBkg = f.slope ? 2 : 1;
		const int nPar = (withPeak ? 1 : 0) + nBkg;
		if(f.nUsed < nPar + 3)
		{
			return f;
		}
		// basis: [g, 1, t] with the peak, [1, t] without; t dropped without a slope
		auto basis = [&](int i, int k) {
			const double t =
			    (binCenter(static_cast<size_t>(f.fitLo + i), binWidth) - centroid) /
			    fitHalf;
			const int j = withPeak ? k : k + 1;
			return j == 0 ? shape[i] : (j == 1 ? 1.0 : t);
		};
		double par[3]   = {};
		auto   evaluate = [&](int i) {
			double v = 0.0;
			for(int k = 0; k < nPar; ++k)
				v += par[k] * basis(i, k);
			return v;
		};
		double m[3][3], v[3], inv[3][3];
		for(int pass = 0; pass < 3; ++pass)  // passes 0, 1: fit; pass 2: covariance only
		{
			for(int j = 0; j < 3; ++j)
			{
				v[j] = 0.0;
				for(int k = 0; k < 3; ++k)
					m[j][k] = (j == k && j >= nPar) ? 1.0 : 0.0;  // pad unused parameters
			}
			for(int i = 0; i < n; ++i)
			{
				if(!use[i])
					continue;
				const double y        = static_cast<double>(h[f.fitLo + i]);
				const double variance = std::max(1.0, pass == 0 ? y : evaluate(i));
				for(int j = 0; j < nPar; ++j)
				{
					v[j] += basis(i, j) * y / variance;
					for(int k = 0; k < nPar; ++k)
						m[j][k] += basis(i, j) * basis(i, k) / variance;
				}
			}
			if(!invertMatrix<3>(m, inv))
			{
				return f;
			}
			if(pass == 2)
				break;
			for(int j = 0; j < nPar; ++j)
			{
				par[j] = 0.0;
				for(int k = 0; k < nPar; ++k)
					par[j] += inv[j][k] * v[k];
			}
		}
		for(int i = 0; i < n; ++i)
		{
			if(!use[i])
				continue;
			const double expected = std::max(1.0, evaluate(i));
			const double d        = static_cast<double>(h[f.fitLo + i]) - expected;
			f.chi2 += d * d / expected;
		}
		if(withPeak)
		{
			f.area = par[0];
			f.p0   = par[1];
			f.p1   = f.slope ? par[2] : 0.0;
			for(int j = 0; j < nPar; ++j)
				for(int k = 0; k < nPar; ++k)
					f.cov[j][k] = inv[j][k];
		}
		else
		{
			f.p0 = par[0];
			f.p1 = f.slope ? par[1] : 0.0;
		}
		f.ok = std::isfinite(f.chi2);
		return f;
	};

	// Choose the centroid with the largest chi2 improvement of (peak + line) over
	// (line only) in its own window: a likelihood-ratio scan as in findPeak.
	const int kScanSteps =
	    clampToInt(std::ceil(2.0 * searchHalf / (0.25 * p.sigma)), 160, 20000);
	std::vector<double> scanImprovement(static_cast<size_t>(kScanSteps) + 1,
	                                    std::numeric_limits<double>::quiet_NaN());
	double              bestImprovement = -std::numeric_limits<double>::infinity();
	double              bestMean        = p.mean;
	int                 bestStep        = -1;
	WindowFit           best;
	for(int step = 0; step <= kScanSteps; ++step)
	{
		const double centroid =
		    p.mean - searchHalf + 2.0 * searchHalf * step / kScanSteps;
		if(centroid < minimumCentroid || centroid > maximumCentroid)
		{
			continue;
		}
		const WindowFit withPeak = fitWindow(centroid, true);
		if(!withPeak.ok || withPeak.area <= 0.0)
		{
			continue;
		}
		const WindowFit lineOnly = fitWindow(centroid, false);
		if(!lineOnly.ok)
		{
			continue;
		}
		const double improvement                   = lineOnly.chi2 - withPeak.chi2;
		scanImprovement[static_cast<size_t>(step)] = improvement;
		if(improvement > bestImprovement)
		{
			bestImprovement = improvement;
			bestMean        = centroid;
			bestStep        = step;
			best            = withPeak;
		}
	}
	if(bestStep < 0 || !best.ok)
	{
		p.status = "FIT_FAILED";
		return integrateLine(h, p, local);
	}

	// Stage 2: fixed window around the stage-1 centroid, fine scan within +-2 sigma.
	const int           fixedLo = best.fitLo, fixedHi = best.fitHi;
	const int           fixedSlope = best.slope ? 1 : 0;
	const int           kFineSteps = 200;  // step sigma/50
	const double        fineHalf   = 2.0 * p.sigma;
	const double        coarseMean = bestMean;
	std::vector<double> fineImprovement(static_cast<size_t>(kFineSteps) + 1,
	                                    std::numeric_limits<double>::quiet_NaN());
	int                 bestFine = -1;
	for(int step = 0; step <= kFineSteps; ++step)
	{
		const double centroid =
		    coarseMean - fineHalf + 2.0 * fineHalf * step / kFineSteps;
		const WindowFit withPeak =
		    fitWindow(centroid, true, fixedLo, fixedHi, fixedSlope);
		if(!withPeak.ok || withPeak.area <= 0.0)
			continue;
		const WindowFit lineOnly =
		    fitWindow(centroid, false, fixedLo, fixedHi, fixedSlope);
		if(!lineOnly.ok)
			continue;
		const double improvement                   = lineOnly.chi2 - withPeak.chi2;
		fineImprovement[static_cast<size_t>(step)] = improvement;
		if(bestFine < 0 || improvement > bestImprovement)
		{
			bestImprovement = improvement;
			bestMean        = centroid;
			bestFine        = step;
			best            = withPeak;
		}
	}
	if(bestFine < 0 || !best.ok)
	{
		p.status = "FIT_FAILED";
		return integrateLine(h, p, local);
	}

	const double significance = std::sqrt(std::max(0.0, bestImprovement));
	if(best.area < 20.0 || significance < cfg_.significanceThreshold())
	{
		p.status = "INSUFFICIENT_DATA";
		return integrateLine(h, p, local);
	}

	p.mean      = bestMean;
	p.area      = best.area;
	p.amplitude = best.area * binWidth / (std::sqrt(2.0 * kPi) * p.sigma);
	{
		// Centroid error from the fixed-window scan: half-width where the chi2
		// improvement stays within 1 of its maximum.
		const double stepADC = 2.0 * fineHalf / kFineSteps;
		const double limit   = bestImprovement - 1.0;
		int          left = bestFine, right = bestFine;
		while(left > 0 && std::isfinite(fineImprovement[left - 1]) &&
		      fineImprovement[left - 1] >= limit)
			--left;
		while(right < kFineSteps && std::isfinite(fineImprovement[right + 1]) &&
		      fineImprovement[right + 1] >= limit)
			++right;
		p.centroidError = std::max(0.5 * (right - left) * stepADC, 0.5 * stepADC);
	}
	const int ndf =
	    std::max(1, best.nUsed - (best.slope ? 4 : 3));  // centroid, area, p0[, p1]
	p.chi2    = best.chi2;
	p.chi2Ndf = best.chi2 / ndf;
	p.found   = true;
	p.status  = "SUCCESS";

	// The linear part as this line's local background, in the LocalBackground form
	// max(1, global) * (p0 + p1 t + p2 t^2 + p3 t^3) with no global model (g = 1).
	constexpr int K    = LocalBackground::kParameters;
	const int     n    = best.fitHi - best.fitLo + 1;
	local.firstBin     = best.fitLo;
	local.lastBin      = best.fitHi;
	local.centreADC    = bestMean;
	local.halfWidthADC = fitHalf;
	local.nFitBins     = best.nUsed;
	local.p[0]         = best.p0;
	local.p[1]         = best.p1;
	// Marginal covariance of (p0, p1) from the joint fit, so the background error
	// under the peak includes its correlation with the area.
	for(int j = 0; j < 2; ++j)
		for(int k = 0; k < 2; ++k)
			local.cov[j][k] = best.cov[j + 1][k + 1];
	local.basis.assign(K * static_cast<size_t>(n), 0.0);
	local.model.assign(static_cast<size_t>(n), 0.0);
	for(int i = 0; i < n; ++i)
	{
		const double t =
		    (binCenter(static_cast<size_t>(best.fitLo + i), binWidth) - bestMean) /
		    fitHalf;
		local.basis[K * i + 0] = 1.0;
		local.basis[K * i + 1] = t;
		local.model[i]         = std::max(0.0, best.p0 + best.p1 * t);
	}
	local.chi2Ndf = p.chi2Ndf;
	local.valid   = true;

	LineResult line = integrateLine(h, p, local);
	line.local      = std::move(local);
	return line;
}

// Fit and integrate every line of the active set (mode). N_mu contributions are assigned separately
// (assignNmu) once the calibration has been validated.
std::vector<STMSpectrumProducer::LineResult> STMSpectrumProducer::makeLines(
    const std::vector<uint64_t>& h,
    double                       a,
    double                       b,
    BackgroundFit const&         background) const
{
	std::vector<LineResult> lines;
	lines.reserve(kNumLines);
	for(size_t i = 0; i < kNumLines; ++i)
	{
		const LineSpec& spec = lines_[i];
		if(mode_ == LineMode::SOURCE)
		{
			lines.push_back(fitSourceLine(h, spec, a, b));
			continue;
		}
		LocalBackground local = fitLocalBackground(h, spec.energy, a, b, background);
		PeakFit         fit;
		if(local.valid)
		{
			// Peak scan on the global model with this line's local background substituted.
			BackgroundFit lineBackground = background;
			std::copy(local.model.begin(),
			          local.model.end(),
			          lineBackground.model.begin() + local.firstBin);
			fit = findPeak(h, spec.energy, spec.name, a, b, lineBackground);
		}
		else
		{
			fit = findPeak(h, spec.energy, spec.name, a, b, background);
		}
		LineResult line = integrateLine(h, fit, local);
		line.local      = std::move(local);
		lines.push_back(std::move(line));
	}
	return lines;
}

// Multiplier from net line counts to stopped muons (BEAM) or source decays
// (SOURCE); 0 for lines that do not contribute (the kIdxCheck slot: 844 keV in
// BEAM, Co-60 in SOURCE).
//   N = net * pileup / (acceptance * algorithmEfficiency * peakEfficiency * yield)
double STMSpectrumProducer::nmuFactor(double energy) const
{
	double peakEfficiency = 0.0, yield = 0.0;
	if(energy == lines_[kIdxNorm1].energy)
	{
		peakEfficiency = normEfficiency_[0];
		yield          = normYield_[0];
	}
	else if(energy == lines_[kIdxNorm2].energy)
	{
		peakEfficiency = normEfficiency_[1];
		yield          = normYield_[1];
	}
	else
	{
		return 0.0;
	}
	// All factors are validated as > 0 in the constructor. acceptance_,
	// algorithmEfficiency_ and pileupCorrection_ are 1 in SOURCE mode.
	return pileupCorrection_ /
	       (acceptance_ * algorithmEfficiency_ * peakEfficiency * yield);
}

// Each significant contributing line gives an independent estimate of the same
// N_mu. Combine them with an inverse-variance weighted mean (not a sum, which
// would count the muons twice).
STMSpectrumProducer::NmuEstimate STMSpectrumProducer::assignNmu(
    std::vector<LineResult>& lines, bool calibrationValid) const
{
	NmuEstimate estimate;
	double      sumWeights = 0.0, sumWeightedValues = 0.0;
	for(auto& line : lines)
	{
		line.contribution      = 0.0;
		line.contributionError = 0.0;
		const double factor    = nmuFactor(line.fit.energy);
		if(factor <= 0.0 || !calibrationValid || !line.significant)
		{
			continue;
		}
		line.contribution      = line.net * factor;
		line.contributionError = line.netError * factor;
		if(line.contributionError > 0.0 && std::isfinite(line.contributionError))
		{
			const double weight = 1.0 / (line.contributionError * line.contributionError);
			sumWeights += weight;
			sumWeightedValues += weight * line.contribution;
			++estimate.nLines;
		}
	}
	if(sumWeights > 0.0)
	{
		estimate.value = sumWeightedValues / sumWeights;
		estimate.error = 1.0 / std::sqrt(sumWeights);
	}
	return estimate;
}

// Build the spectrum model (background + fitted peaks), then calculate Pearson
// residuals, chi-square and the residual power spectrum.
void STMSpectrumProducer::computeSpectrumDiagnostics(
    const std::vector<uint64_t>&   histogram,
    const std::vector<LineResult>& lines,
    const BackgroundFit&           background,
    std::vector<double>&           residuals,
    std::vector<double>&           fftPower,
    double&                        chi2,
    double&                        chi2Ndf) const
{
	const size_t nBins = histogram.size();
	residuals.assign(nBins, 0.0);
	fftPower.clear();
	chi2    = 0.0;
	chi2Ndf = 0.0;
	if(nBins == 0)
	{
		return;
	}

	std::vector<double> model = background.model;
	model.resize(nBins, 0.0);
	// SOURCE has no global model: only bins inside a line's fit window are compared.
	const bool        windowsOnly = mode_ == LineMode::SOURCE;
	std::vector<char> compared(nBins, windowsOnly ? 0 : 1);
	// Around each line the local background replaces the global one.
	for(const auto& line : lines)
	{
		const auto& local = line.local;
		if(!local.valid || local.lastBin >= static_cast<int>(nBins))
		{
			continue;
		}
		std::copy(local.model.begin(), local.model.end(), model.begin() + local.firstBin);
		std::fill(
		    compared.begin() + local.firstBin, compared.begin() + local.lastBin + 1, 1);
	}
	if(windowsOnly && !histogram.empty())
	{
		// Bins the source fit left out (near unfitted source lines) have no model.
		const double a = cfg_.calibrationA(), b = cfg_.calibrationB();
		const double w = cfg_.adcPerBin();
		for(size_t i = 0; i < nBins; ++i)
		{
			if(!compared[i])
				continue;
			const double x = binCenter(i, w);
			for(const double other : excludedEnergies_)
			{
				bool fitted = false;
				for(size_t k = 0; k < kNumLines; ++k)
					fitted = fitted || lines_[k].energy == other;
				if(!fitted && std::abs(x - expectedADC(other, a, b)) <
				                  kLocalExclusionSigma * expectedSigmaADC(other, a) + w)
				{
					compared[i] = 0;
					break;
				}
			}
		}
	}
	const double binWidth    = cfg_.adcPerBin();
	size_t       nFoundPeaks = 0;
	for(const auto& line : lines)
	{
		const auto& p = line.fit;
		if(!p.found || p.sigma <= 0.0 || p.area <= 0.0)
		{
			continue;
		}
		++nFoundPeaks;
		// Only bins within 8 sigma (+1 bin) carry any of the peak.
		const int first =
		    clampToInt(std::floor((p.mean - 8.0 * p.sigma) / binWidth) - 1.0,
		               0,
		               static_cast<int>(nBins) - 1);
		const int last = clampToInt(std::floor((p.mean + 8.0 * p.sigma) / binWidth) + 1.0,
		                            0,
		                            static_cast<int>(nBins) - 1);
		for(int i = first; i <= last; ++i)
		{
			model[i] += p.area * binFraction(i, binWidth, p.mean, p.sigma);
		}
	}
	size_t nCompared = 0;
	for(size_t i = 0; i < nBins; ++i)
	{
		if(!compared[i])
		{
			continue;  // residual stays 0
		}
		++nCompared;
		const double expected = std::max(1.0, model[i]);
		const double delta    = static_cast<double>(histogram[i]) - expected;
		residuals[i]          = delta / std::sqrt(expected);
		chi2 += residuals[i] * residuals[i];
	}
	// BEAM: 4 global background parameters, kParameters per local background and
	// (centroid, amplitude) per fitted peak; sigma is fixed.
	// SOURCE: 2 (p0, p1) per line window and (centroid, amplitude) per fitted peak.
	size_t nLocal = 0;
	for(const auto& line : lines)
	{
		nLocal += line.local.valid ? 1 : 0;
	}
	const size_t nParameters =
	    windowsOnly ? 2 * nLocal + 2 * nFoundPeaks
	                : 4 + LocalBackground::kParameters * nLocal + 2 * nFoundPeaks;
	const size_t ndf = nCompared > nParameters ? nCompared - nParameters : 1;
	chi2Ndf          = chi2 / static_cast<double>(ndf);

	// O(N log N) FFT; same output as the previous direct DFT (nBins/2 entries).
	fftPower = powerSpectrum(residuals);
}

// Write one run or subrun spectrum snapshot using the same histogram and
// measured peak moments that feed the normalization calculation.
void STMSpectrumProducer::writeSpectrumJson(std::ofstream&                 out,
                                            const std::vector<uint64_t>&   histogram,
                                            const std::vector<LineResult>& lines,
                                            const BackgroundFit&           background,
                                            bool               calibrationValid,
                                            double             a,
                                            double             b,
                                            const std::string& calibrationStatus) const
{
	std::vector<double> residuals, fftPower;
	double              chi2 = 0.0, chi2Ndf = 0.0;
	computeSpectrumDiagnostics(
	    histogram, lines, background, residuals, fftPower, chi2, chi2Ndf);

	out << "{\"adc_max\":" << cfg_.adcMax() << ",\"adc_per_bin\":" << cfg_.adcPerBin()
	    << ",\"nbins\":" << histogram.size() << ",\"calibration\":{\"a\":";
	writeJsonNumber(out, a);
	out << ",\"b\":";
	writeJsonNumber(out, b);
	out << ",\"valid\":";
	writeJsonBoolean(out, calibrationValid);
	out << ",\"status\":\"" << calibrationStatus << "\"}"
	    << ",\"resolution\":{\"noise_keV\":" << resolution().noise
	    << ",\"stat_keV_sqrt\":" << resolution().stat
	    << ",\"drift\":" << resolution().drift << ",\"fwhm_keV_"
	    << keVLabel(lines_[kIdxNorm1].energy)
	    << "\":" << fwhmKeV(lines_[kIdxNorm1].energy) << ",\"fwhm_keV_"
	    << keVLabel(lines_[kIdxNorm2].energy)
	    << "\":" << fwhmKeV(lines_[kIdxNorm2].energy) << "}"
	    << ",\"fit_model\":{";
	if(mode_ == LineMode::SOURCE)
	{
		out << "\"background\":\"none (source: no bremsstrahlung continuum)\","
		    << "\"local_background\":\"p0+p1*t, t=(adc-centre_adc)/half_width_adc, "
		       "fitted together with the peak in each line window\",";
	}
	else
	{
		out << "\"background\":\"fill*(amplitude/(exp(b1*E)+b2)+constant), E[MeV], "
		       "averaged over the filled part of each bin\","
		    << "\"local_background\":\"max(1,global)*(p0+p1*t+p2*t^2+p3*t^3), "
		       "t=(adc-centre_adc)/half_width_adc, per beam line\",";
	}
	out << "\"peak\":\"local_gaussian_fixed_resolution\","
	    << "\"width_model\":\"FWHM[keV]=sqrt(noise^2+stat^2*E+(drift*E)^2), "
	       "bin-integrated\"}"
	    << ",\"background_fit\":{\"model\":\""
	    << (mode_ == LineMode::SOURCE ? "none" : "bremsstrahlung") << "\",\"amplitude\":";
	writeJsonNumber(out, background.amplitude);
	out << ",\"b1_per_MeV\":";
	writeJsonNumber(out, background.b1PerMeV);
	out << ",\"b2\":";
	writeJsonNumber(out, background.b2);
	out << ",\"constant\":";
	writeJsonNumber(out, background.constant);
	out << ",\"fit_min_keV\":";
	writeJsonNumber(out, background.fitMinKeV);
	out << ",\"fit_max_keV\":";
	writeJsonNumber(out, background.fitMaxKeV);
	out << ",\"n_fit_bins\":" << background.nFitBins
	    << ",\"converged\":" << (background.converged ? "true" : "false")
	    << ",\"chi2_ndf\":";
	writeJsonNumber(out, background.chi2Ndf);
	out << "},\"chi2\":";
	writeJsonNumber(out, chi2);
	out << ",\"chi2_ndf\":";
	writeJsonNumber(out, chi2Ndf);

	out << ",\"histogram\":[";
	for(size_t i = 0; i < histogram.size(); ++i)
	{
		if(i > 0)
		{
			out << ',';
		}
		out << histogram[i];
	}
	out << "],\"residuals\":[";
	for(size_t i = 0; i < residuals.size(); ++i)
	{
		if(i > 0)
		{
			out << ',';
		}
		writeJsonNumber(out, residuals[i]);
	}
	out << "],\"fft_power\":[";
	for(size_t i = 0; i < fftPower.size(); ++i)
	{
		if(i > 0)
		{
			out << ',';
		}
		writeJsonNumber(out, fftPower[i]);
	}
	out << "],\"peaks\":[";
	for(size_t i = 0; i < lines.size(); ++i)
	{
		const LineResult& line         = lines[i];
		const bool        peakWasFound = line.fit.found;

		// Height is the content of the bin holding the fitted centroid; 0 when not found.
		uint64_t peakHeight = 0;
		if(peakWasFound && !histogram.empty())
		{
			const int lastHistogramBin = static_cast<int>(histogram.size()) - 1;
			const int peakBin =
			    clampToInt(line.fit.mean / cfg_.adcPerBin(), 0, lastHistogramBin);
			peakHeight = histogram[peakBin];
		}

		if(i > 0)
		{
			out << ',';
		}
		out << "{\"name\":\"" << line.fit.name << "\",\"energy\":" << line.fit.energy
		    << ",\"mean\":";
		writeJsonNumberOrZero(out, peakWasFound, line.fit.mean);
		out << ",\"sigma\":";
		writeJsonNumberOrZero(out, peakWasFound, line.fit.sigma);
		out << ",\"area\":";
		writeJsonNumberOrZero(out, peakWasFound, line.fit.area);
		out << ",\"amplitude\":";
		writeJsonNumberOrZero(out, peakWasFound, line.fit.amplitude);
		out << ",\"centroid_error_adc\":";
		writeJsonNumberOrZero(out, peakWasFound, line.fit.centroidError);
		out << ",\"fit_chi2\":";
		writeJsonNumberOrZero(out, peakWasFound, line.fit.chi2);
		out << ",\"fit_chi2_ndf\":";
		writeJsonNumberOrZero(out, peakWasFound, line.fit.chi2Ndf);
		out << ",\"height\":" << peakHeight << ",\"found\":";
		writeJsonBoolean(out, peakWasFound);
		out << ",\"status\":\"" << line.fit.status
		    << "\",\"local_background\":{\"valid\":";
		const LocalBackground& local = line.local;
		writeJsonBoolean(out, local.valid);
		out << ",\"first_bin\":" << local.firstBin << ",\"last_bin\":" << local.lastBin
		    << ",\"n_fit_bins\":" << local.nFitBins << ",\"centre_adc\":";
		writeJsonNumber(out, local.centreADC);
		out << ",\"half_width_adc\":";
		writeJsonNumber(out, local.halfWidthADC);
		out << ",\"p0\":";
		writeJsonNumber(out, local.p[0]);
		out << ",\"p1\":";
		writeJsonNumber(out, local.p[1]);
		out << ",\"p2\":";
		writeJsonNumber(out, local.p[2]);
		out << ",\"p3\":";
		writeJsonNumber(out, local.p[3]);
		out << ",\"chi2_ndf\":";
		writeJsonNumber(out, local.chi2Ndf);
		out << "}}";
	}
	out << "]}";
}

// Pull it all together and write metrics to json
void STMSpectrumProducer::writeJson(int                          ch,
                                    int                          run,
                                    int                          subrun,
                                    const std::vector<uint64_t>& runHist,
                                    const std::vector<uint64_t>& subrunHist,
                                    double                       a,
                                    double                       b,
                                    uint64_t                     runOverflow,
                                    uint64_t                     subrunOverflow,
                                    uint64_t                     runZero,
                                    uint64_t                     subrunZero,
                                    uint64_t                     runMalformed,
                                    uint64_t                     subrunMalformed)
{
	// The source calibration is fixed. Online data only checks whether the measured
	// centroids of the two normalization lines (347 and 1809 keV in BEAM, 662 and
	// 344 keV in SOURCE) are consistent with it. We DO NOT recalibrate
	// the detector from beam data.
	// SOURCE: no bremsstrahlung continuum, so no global background fit; every line
	// carries its own linear background (fitSourceLine). The empty model keeps the
	// per-bin vectors the right size.
	auto globalBackground = [&](const std::vector<uint64_t>& hist) {
		if(mode_ != LineMode::SOURCE)
			return fitGlobalBackground(hist, a, b);
		BackgroundFit none;
		none.model.assign(hist.size(), 0.0);
		return none;
	};
	const BackgroundFit runBackground    = globalBackground(runHist);
	const BackgroundFit subrunBackground = globalBackground(subrunHist);
	auto                runLines         = makeLines(runHist, a, b, runBackground);
	auto                subLines         = makeLines(subrunHist, a, b, subrunBackground);

	const LineResult& lineNorm1 = runLines[kIdxNorm1];
	const LineResult& lineCheck = runLines[kIdxCheck];
	const LineResult& lineNorm2 = runLines[kIdxNorm2];

	// Check live calibration on the measured lines against the source calibration
	auto calibrationConsistent = [&](PeakFit const& peak) {
		if(!peak.found)
		{
			return false;
		}
		const double expected = expectedADC(peak.energy, a, b);
		// 3 sigma, where sigma includes the bin-width term: the centroid cannot be
		// required to sit closer than the binning allows.
		const double sigma    = expectedSigmaADC(peak.energy, a);
		const double binWidth = cfg_.adcPerBin();
		const double tolerance =
		    3.0 * std::sqrt(sigma * sigma + binWidth * binWidth / 12.0);
		return std::isfinite(expected) && std::abs(peak.mean - expected) <= tolerance;
	};

	// Are the peak lines significant enough above background to check?
	const bool enoughCalibrationData = lineNorm1.fit.found && lineNorm2.fit.found &&
	                                   lineNorm1.significant && lineNorm2.significant;

	// The fixed source calibration is validated by the two normalization lines.
	// The check line (844 keV / Co-60) is diagnostic ONLY and must not prevent
	// online normalization.
	const bool  valid = enoughCalibrationData && calibrationConsistent(lineNorm1.fit) &&
	                    calibrationConsistent(lineNorm2.fit);
	std::string calibrationStatusOut;
	if(valid)
	{
		calibrationStatusOut = "source_validated";
	}
	else if(enoughCalibrationData)
	{
		calibrationStatusOut = "source_mismatch";
	}
	else
	{
		calibrationStatusOut = "insufficient_peaks";
	}

	std::string checkStatus;
	if(!lineCheck.fit.found)
	{
		checkStatus = "not_found";
	}
	else if(!lineCheck.significant)
	{
		checkStatus = "below_significance";
	}
	else if(calibrationConsistent(lineCheck.fit))
	{
		checkStatus = "consistent";
	}
	else
	{
		checkStatus = "mismatch";
	}

	const NmuEstimate runNmu    = assignNmu(runLines, valid);
	const NmuEstimate subrunNmu = assignNmu(subLines, valid);
	const uint64_t    runCounts =
	    std::accumulate(runHist.begin(), runHist.end(), uint64_t(0));
	const uint64_t subrunCounts =
	    std::accumulate(subrunHist.begin(), subrunHist.end(), uint64_t(0));

	auto writeLines = [this](std::ofstream& out, const std::vector<LineResult>& lines) {
		out << "[";
		for(size_t i = 0; i < lines.size(); ++i)
		{
			const LineResult& line             = lines[i];
			const bool        contributesToNmu = nmuFactor(line.fit.energy) > 0.0;
			const bool        peakWasFound     = line.fit.found;

			if(i > 0)
			{
				out << ",";
			}
			out << "{\"name\":\"" << line.fit.name
			    << "\",\"energy_keV\":" << line.fit.energy << ",\"contributes_to_nmu\":";
			writeJsonBoolean(out, contributesToNmu);
			out << ",\"status\":\"" << line.status << "\",\"fit_status\":\""
			    << line.fit.status << "\",\"found\":";
			writeJsonBoolean(out, peakWasFound);
			out << ",\"mean_adc\":";
			writeJsonNumberOrZero(out, peakWasFound, line.fit.mean);
			out << ",\"sigma_adc\":";
			writeJsonNumberOrZero(out, peakWasFound, line.fit.sigma);
			out << ",\"background_method\":\"" << line.backgroundMethod << "\""
			    << ",\"low_bin\":" << line.lowBin << ",\"high_bin\":" << line.highBin
			    << ",\"gross\":";
			writeJsonNumber(out, line.gross);
			out << ",\"background\":";
			writeJsonNumber(out, line.background);
			out << ",\"net\":";
			writeJsonNumber(out, line.net);
			out << ",\"net_error\":";
			writeJsonNumber(out, line.netError);
			out << ",\"significance\":";
			writeJsonNumber(out, line.significance);
			out << ",\"significant\":";
			writeJsonBoolean(out, line.significant);
			out << ",\"nmu_contribution\":";
			writeJsonNumber(out, line.contribution);
			out << ",\"nmu_contribution_error\":";
			writeJsonNumber(out, line.contributionError);
			out << "}";
		}
		out << "]";
	};

	// Write one normalization snapshot (run or subrun)
	auto writeSnapshot = [&](std::ofstream&                 out,
	                         const std::vector<LineResult>& lines,
	                         NmuEstimate const&             nmu,
	                         uint64_t                       counts,
	                         uint64_t                       overflow,
	                         uint64_t                       zero,
	                         uint64_t                       malformed) {
		const LineResult& lNorm1           = lines[kIdxNorm1];
		const LineResult& lNorm2           = lines[kIdxNorm2];
		const bool        significantNorm1 = lNorm1.fit.found && lNorm1.significant;
		const bool        significantNorm2 = lNorm2.fit.found && lNorm2.significant;
		const bool        anyFitFailed =
		    lNorm1.fit.status == "FIT_FAILED" || lNorm2.fit.status == "FIT_FAILED";
		const bool anyInsufficient = lNorm1.fit.status == "INSUFFICIENT_DATA" ||
		                             lNorm2.fit.status == "INSUFFICIENT_DATA";

		std::string status;
		if(counts == 0)
		{
			status = "NO_DATA";
		}
		else if(!valid)
		{
			status = "CALIBRATION_INVALID";
		}
		else if(significantNorm1 && significantNorm2)
		{
			status = "SUCCESS";
		}
		else if(significantNorm1 || significantNorm2)
		{
			status = "PARTIAL";
		}
		else if(anyFitFailed)
		{
			status = "FIT_FAILED";
		}
		else if(anyInsufficient)
		{
			status = "INSUFFICIENT_DATA";
		}
		else
		{
			status = "BELOW_SIGNIFICANCE";
		}

		const bool normalizationValid = valid && nmu.nLines > 0;

		out << "{\"status\":\"" << status << "\",\"valid\":";
		writeJsonBoolean(out, normalizationValid);
		out << ",\"calibration_valid\":";
		writeJsonBoolean(out, valid);
		out << ",\"normalization_valid\":";
		writeJsonBoolean(out, normalizationValid);
		out << ",\"total_counts\":" << counts << ",\"overflow_counts\":" << overflow
		    << ",\"zero_height_counts\":" << zero
		    << ",\"malformed_ph_payloads\":" << malformed << ",\"nmu\":";
		writeJsonNumber(out, nmu.value);
		out << ",\"nmu_error\":";
		writeJsonNumber(out, nmu.error);
		out << ",\"nmu_lines_used\":" << nmu.nLines << ",\"lines\":";
		writeLines(out, lines);
		out << "}";
	};

	const std::string           path = outputPath(ch, run, subrun);
	const std::filesystem::path snapshotPath(path);
	std::error_code             filesystemError;
	std::filesystem::create_directories(snapshotPath.parent_path(), filesystemError);
	if(filesystemError)
	{
		return;
	}
	const std::string tmp = path + ".tmp";
	std::ofstream     out(tmp, std::ios::out | std::ios::trunc);
	if(!out)
	{
		return;
	}
	// JSON keys carry the integer keV of the normalization lines (347/1809 in BEAM).
	const std::string n1 = keVLabel(lines_[kIdxNorm1].energy);
	const std::string n2 = keVLabel(lines_[kIdxNorm2].energy);
	out.precision(10);
	out << "{\n"
	    << "\"channel\":" << ch << ",\n"
	    << "\"detector\":\"" << detectorName(ch) << "\",\n"
	    << "\"mode\":\"" << modeName() << "\",\n"
	    << "\"run\":" << run << ",\n"
	    << "\"subrun\":" << subrun << ",\n"
	    << "\"timestamp\":" << std::time(nullptr) << ",\n"
	    << "\"spectrum\":{\n\"run\":";
	writeSpectrumJson(
	    out, runHist, runLines, runBackground, valid, a, b, calibrationStatusOut);
	out << ",\n\"subrun\":";
	writeSpectrumJson(
	    out, subrunHist, subLines, subrunBackground, valid, a, b, calibrationStatusOut);
	out << "\n},\n\"normalization\":{\n"
	    << "\"source\":\"FIXED_SOURCE_CALIBRATION\",\n"
	    << "\"calibration_status\":\"" << calibrationStatusOut << "\",\n"
	    << "\"mode\":\"" << modeName()
	    << "\",\n"
	    // What the DQM pages report: N_mu in BEAM; in SOURCE the per-line integral
	    // counts (net). The corrected values (nmu, nmu_contribution) are still
	    // computed and written in SOURCE mode, for reference only.
	    << "\"reported_quantity\":\""
	    << (mode_ == LineMode::SOURCE ? "integral_counts" : "nmu") << "\",\n"
	    << "\"validation_" << keVLabel(lines_[kIdxCheck].energy) << "\":\"" << checkStatus
	    << "\",\n"
	    << "\"calibration\":{\"source\":\"fcl\",\"a\":";
	writeJsonNumber(out, a);
	out << ",\"b\":";
	writeJsonNumber(out, b);
	out << ",\"valid\":";
	writeJsonBoolean(out, valid);
	out << "},\n"
	    << "\"peak_estimator\":\"resolution_constrained_gaussian\",\n"
	    << "\"nmu_estimator\":\"inverse_variance_weighted_mean_" << n1 << "_" << n2
	    << "\",\n"
	    << "\"integration_sigma\":" << cfg_.integrationSigma() << ",\n"
	    << "\"significance_threshold\":" << cfg_.significanceThreshold()
	    << ",\n"
	    // The factors nmuFactor uses (BEAM: from the fcl; SOURCE: 1)
	    << "\"factors\":{\"geometric_acceptance\":" << acceptance_
	    << ",\"algorithm_efficiency\":" << algorithmEfficiency_
	    << ",\"pileup_correction\":" << pileupCorrection_ << ",\"yield_" << n1
	    << "\":" << normYield_[0] << ",\"yield_" << n2 << "\":" << normYield_[1]
	    << ",\"efficiency_" << n1 << "\":" << normEfficiency_[0] << ",\"efficiency_" << n2
	    << "\":" << normEfficiency_[1] << "},\n"
	    << "\"run\":";
	writeSnapshot(out, runLines, runNmu, runCounts, runOverflow, runZero, runMalformed);
	out << ",\n\"subrun\":";
	writeSnapshot(out,
	              subLines,
	              subrunNmu,
	              subrunCounts,
	              subrunOverflow,
	              subrunZero,
	              subrunMalformed);
	out << "\n}\n}\n";
	out.close();
	if(!out)
	{
		std::remove(tmp.c_str());
		return;
	}
	if(std::rename(tmp.c_str(), path.c_str()) != 0)
	{
		std::remove(tmp.c_str());
		return;
	}

	// Append this subrun to run_<R>/history.jsonl: one small JSON object per line
	// with only what the Normalization and Trends pages' history charts need
	// (cumulative run N_mu, per-line net counts and centroid shifts), so the page can rebuild the run's
	// history without downloading every full snapshot (~50 kB each). Append-only;
	// a re-written subrun appears twice and the page keeps the last entry.
	{
		const std::filesystem::path historyPath =
		    snapshotPath.parent_path() / "history.jsonl";
		std::ofstream history(historyPath.string(), std::ios::out | std::ios::app);
		if(history)
		{
			history.precision(10);
			history << "{\"subrun\":" << subrun << ",\"timestamp\":" << std::time(nullptr)
			        << ",\"mode\":\"" << modeName() << "\",\"nmu\":";
			writeJsonNumber(history, runNmu.value);
			history << ",\"nmu_error\":";
			writeJsonNumber(history, runNmu.error);
			history << ",\"lines\":[";
			for(size_t i = 0; i < runLines.size(); ++i)
			{
				const LineResult& line = runLines[i];
				history << (i ? "," : "") << "{\"name\":\"" << line.fit.name
				        << "\",\"energy_keV\":" << line.fit.energy
				        << ",\"contributes_to_nmu\":";
				writeJsonBoolean(history, nmuFactor(line.fit.energy) > 0.0);
				history << ",\"net\":";
				writeJsonNumber(history, line.net);
				history << ",\"net_error\":";
				writeJsonNumber(history, line.netError);
				// Centroid vs the fixed calibration (Trends page line stability), with
				// the tolerance calibrationConsistent applies, both in keV; null when
				// the line was not found.
				history << ",\"found\":";
				writeJsonBoolean(history, line.fit.found);
				history << ",\"shift_keV\":";
				if(line.fit.found)
					writeJsonNumber(history, a * line.fit.mean + b - line.fit.energy);
				else
					history << "null";
				history << ",\"shift_tolerance_keV\":";
				{
					const double sigma    = expectedSigmaADC(line.fit.energy, a);
					const double binWidth = cfg_.adcPerBin();
					writeJsonNumber(
					    history,
					    std::abs(a) * 3.0 *
					        std::sqrt(sigma * sigma + binWidth * binWidth / 12.0));
				}
				history << "}";
			}
			history << "]}\n";
		}
	}

	// Keep a small per-detector pointer to the newest completed snapshot so the
	// monitoring page can find it without scanning run directories. The actual
	// history remains immutable, one JSON file per run/subrun.
	const std::filesystem::path detectorDirectory =
	    snapshotPath.parent_path().parent_path();
	const std::filesystem::path latestPath = detectorDirectory / "latest.json";
	const std::filesystem::path latestTmp  = latestPath.string() + ".tmp";
	std::ofstream latest(latestTmp.string(), std::ios::out | std::ios::trunc);
	if(!latest)
	{
		return;
	}
	latest << "{\"run\":" << run << ",\"subrun\":" << subrun << ",\"file\":\"run_" << run
	       << "/subrun_" << std::setw(4) << std::setfill('0') << subrun << ".json\"}\n";
	latest.close();
	if(!latest ||
	   std::rename(latestTmp.string().c_str(), latestPath.string().c_str()) != 0)
	{
		std::remove(latestTmp.string().c_str());
	}

	// List of runs/subruns for the pages' run and subrun pickers.
	writeSnapshotIndex(detectorDirectory);
}

// Finalise the current subrun: write its file and advance the internal counter.
void STMSpectrumProducer::endThisSubRun()
{
	if(currentRun_ < 0 || currentSubrun_ < 0)
	{
		return;
	}

	// One snapshot per detector that has sent fragments in this run; a detector
	// that is not connected gets no files.
	for(int ch = 0; ch < kNumChannels; ++ch)
	{
		const ChannelData& c = channels_[ch];
		if(!c.seenInRun)
		{
			continue;
		}
		activeChannel_ = ch;  // resolution of this detector for the fits
		writeJson(ch,
		          currentRun_,
		          currentSubrun_,
		          c.runHist,
		          c.subrunHist,
		          cfg_.calibrationA(),
		          cfg_.calibrationB(),
		          c.runOverflow,
		          c.subrunOverflow,
		          c.runZero,
		          c.subrunZero,
		          c.runMalformed,
		          c.subrunMalformed);
	}

	resetSubrun();
	++currentSubrun_;
}

// Reset per-subrun histogram, not per-run
void STMSpectrumProducer::resetSubrun()
{
	for(auto& c : channels_)
	{
		std::fill(c.subrunHist.begin(), c.subrunHist.end(), 0);
		c.subrunOverflow = c.subrunZero = c.subrunMalformed = 0;
	}
	subrunHasData_ = false;
}

// Flush the subrun that is still open when the job ends; without this the last
// subrun of a job is never written unless its end marker was seen.
void STMSpectrumProducer::endJob()
{
	if(currentRun_ >= 0 && subrunHasData_)
	{
		endThisSubRun();
	}
}

// Main function - loops over containers and fills the histograms
void STMSpectrumProducer::analyze(art::Event const& event)
{
	const int run       = static_cast<int>(event.run());
	const int artSubrun = static_cast<int>(event.subRun());
	if(currentRun_ != run)
	{
		// ART run transitions are used to initialise the next run and as a fallback
		// to close the previous subrun if its in-container marker was not observed.
		if(currentRun_ >= 0)
		{
			if(subrunHasData_)
			{
				endThisSubRun();
			}
			else
			{
				resetSubrun();
			}
		}
		currentRun_    = run;
		currentSubrun_ = artSubrun;
		for(auto& c : channels_)
		{
			std::fill(c.runHist.begin(), c.runHist.end(), 0);
			std::fill(c.subrunHist.begin(), c.subrunHist.end(), 0);
			c.runOverflow = c.subrunOverflow = c.runZero = c.subrunZero = 0;
			c.runMalformed = c.subrunMalformed = 0;
			c.seenInRun                        = false;
		}
		subrunHasData_ = false;
	}
	else if(artSubrun > currentSubrun_)
	{
		// ART metadata is only a fallback if it has advanced beyond our marker-based counter.
		// If ART metadata is behind the counter, keep the internally counted subrun.
		if(subrunHasData_)
		{
			endThisSubRun();
		}
		else
		{
			resetSubrun();
		}
		currentSubrun_ = artSubrun;
	}

	const int adcMax    = cfg_.adcMax();
	const int adcPerBin = cfg_.adcPerBin();

	// The event carries the containers of both detectors. The end-of-subrun marker
	// can appear in more than one container of the same event: act on it once so
	// the subrun counter does not skip ahead and no empty snapshot is written.
	bool endOfSubrunHandled = false;

	auto handle = event.getValidHandle<std::vector<artdaq::Fragment>>(cfg_.moduleTag());
	for(auto const& frag : *handle)
	{
		if(frag.type() != artdaq::Fragment::ContainerFragmentType)
		{
			continue;
		}
		artdaq::ContainerFragment cont(frag);
		// phNum is scoped to the container. Assumes RAW precedes PH within the dataset container.
		uint16_t phNum     = 0;
		bool     havePHNum = false;
		for(size_t i = 0; i < cont.block_count(); ++i)
		{
			auto inner = cont.at(i);
			// Explicit EndOfSubRun marker: finalise the current normalization snapshot
			// exactly at this point in the container sequence.
			if(inner->fragmentID() == kEndOfSubRunFragmentID)
			{
				if(!endOfSubrunHandled)
				{
					endThisSubRun();
					endOfSubrunHandled = true;
				}
				continue;
			}
			mu2e::STMFragment stm(*inner);
			const int         ch = detectorChannel(stm);
			if(ch < 0)
			{
				continue;
			}
			ChannelData& c = channels_[ch];
			c.seenInRun    = true;

			if(stm.isRaw())
			{
				phNum     = stm.phCount();
				havePHNum = true;
			}
			if(!stm.isPH())
			{
				continue;
			}
			subrunHasData_ = true;
			if(!havePHNum)
			{
				continue;
			}
			// Blocks always arrive as RAW -> ZS -> PH, so each RAW count belongs to the
			// next PH block only. Consuming it here is a guard against stale reuse.
			const uint16_t phCount = phNum;
			havePHNum              = false;

			const int16_t* data         = stm.payloadBegin();
			const uint8_t* dataEndBytes = inner->dataEndBytes();
			const uint8_t* dataBytes    = reinterpret_cast<const uint8_t*>(data);
			if(data == nullptr || dataEndBytes == nullptr || dataBytes > dataEndBytes)
			{
				++c.runMalformed;
				++c.subrunMalformed;
				continue;
			}
			const size_t availableBytes = static_cast<size_t>(dataEndBytes - dataBytes);
			const size_t availablePairs = availableBytes / sizeof(int16_t) / 2;
			const size_t pairsToRead =
			    std::min(static_cast<size_t>(phCount), availablePairs);
			if(pairsToRead < static_cast<size_t>(phCount))
			{
				++c.runMalformed;
				++c.subrunMalformed;
			}
			const size_t n = 2 * pairsToRead;
			for(size_t j = 1; j < n; j += 2)
			{
				const int height = -static_cast<int>(data[j]);
				if(height == 0)
				{
					++c.runZero;
					++c.subrunZero;
					continue;
				}
				if(height < 0)
				{
					continue;  // positive-going payload entries are ignored
				}
				if(height >= adcMax)
				{
					++c.runOverflow;
					++c.subrunOverflow;
					continue;
				}
				const size_t bin = static_cast<size_t>(height / adcPerBin);
				if(bin >= c.runHist.size())
				{
					++c.runOverflow;
					++c.subrunOverflow;
					continue;
				}
				++c.runHist[bin];
				++c.subrunHist[bin];
			}
		}
	}
}

DEFINE_ART_MODULE(ots::STMSpectrumProducer)
