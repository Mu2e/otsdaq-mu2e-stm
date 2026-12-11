#ifndef OTS_STMSPECTRUMPRODUCER_HH
#define OTS_STMSPECTRUMPRODUCER_HH

#include <array>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>
#include "art/Framework/Core/EDAnalyzer.h"
#include "art/Framework/Principal/Event.h"
#include "fhiclcpp/types/Atom.h"
#include "fhiclcpp/types/Comment.h"
#include "fhiclcpp/types/Name.h"
#include "fhiclcpp/types/Table.h"

namespace ots
{

class STMSpectrumProducer : public art::EDAnalyzer
{
  public:
	// Which set of lines the spectrum fits, calibration check and normalization use.
	// Each set has three slots: two normalization lines and one check-only line.
	//   BEAM   (0): Al muonic 347 keV and 1809 keV normalize, 844 keV is the check.
	//   SOURCE (1): Cs-137 662 keV and Eu-152 344 keV normalize, Co-60 1332 keV is
	//               the check (it takes the place of 844 keV).
	//   BACKGROUND (2): no source and no beam: known background lines monitor the
	//               calibration only (nothing is normalized). The lines depend on
	//               the detector: HPGe (in lead) 207mPb 569.7 and 1063.7 keV, check
	//               511 keV; LaBr Pb-214 351.9 and Bi-214 609.3 keV, check 511 keV.
	enum class LineMode : int
	{
		BEAM       = 0,
		SOURCE     = 1,
		BACKGROUND = 2
	};

	struct Config
	{
		fhicl::Atom<int> mode{
		    fhicl::Name("mode"),
		    fhicl::Comment("Line set for spectrum fits and normalization: 0 = BEAM "
		                   "(347/844/1809 keV), 1 = SOURCE (Cs-137 662, Co-60 1332, "
		                   "Eu-152 344 keV; Co-60 does not contribute to normalization), "
		                   "2 = BACKGROUND (calibration monitor on background lines, "
		                   "no normalization: HPGe 207mPb 570/1064 keV, LaBr Pb-214 352 / "
		                   "Bi-214 609 keV, 511 keV check on both)"),
		    static_cast<int>(LineMode::BEAM)};
		fhicl::Atom<std::string> moduleTag{fhicl::Name("moduleTag")};
		fhicl::Atom<std::string> jsonBasePath{fhicl::Name("jsonBasePath")};
		fhicl::Atom<int>         adcMax{
		    fhicl::Name("adcMax"),
		    fhicl::Comment(
		        "Pulse heights >= adcMax go to the overflow counter. 3867 ADC = "
		        "4 MeV with the default calibration (1289 bins of 3 ADC)"),
		    3867};
		fhicl::Atom<int>    adcPerBin{fhicl::Name("adcPerBin"), 3};
		fhicl::Atom<double> integrationSigma{fhicl::Name("integrationSigma"), 3.0};
		fhicl::Atom<int>    keepSnapshotRuns{
		    fhicl::Name("keepSnapshotRuns"),
		    fhicl::Comment("Keep the subrun snapshot files of only the newest N runs per "
		                   "detector; older runs keep just history.jsonl (Trends and "
		                   "Normalization history). 0 keeps everything."),
		    30};
		fhicl::Atom<bool> baselineDiagnostic{
		    fhicl::Name("baselineDiagnostic"),
		    fhicl::Comment("Rough baseline/noise diagnostic from the non-prescaled RAW windows "
		                   "(sample and sample-difference histograms; ~10% of this module's "
		                   "CPU). Not used in any fit. false skips the RAW samples."),
		    true};
		fhicl::Atom<double> significanceThreshold{fhicl::Name("significanceThreshold"),
		                                          5.0};
		fhicl::Atom<double> peakSearchWindowKeV{
		    fhicl::Name("peakSearchWindowKeV"),
		    fhicl::Comment("Half-width [keV] around the expected line position in which "
		                   "the centroid is searched (at least 4 sigma)"),
		    80.0};
		fhicl::Atom<double> minPeakArea{
		    fhicl::Name("minPeakArea"),
		    fhicl::Comment("Smallest fitted peak area [counts] accepted as found; "
		                   "smaller peaks are INSUFFICIENT_DATA"),
		    20.0};
		fhicl::Atom<double> backgroundFitMinEnergy{
		    fhicl::Name("backgroundFitMinEnergy"),
		    fhicl::Comment("Lowest energy [keV] used by the global background fit. Bins "
		                   "below (threshold roll-off) get the extrapolated model"),
		    60.0};

		// Fixed source calibration per detector, E[keV] = a * ADC + b.
		// Beam lines only validate it; it is never refitted online. Defaults are
		// the simulation values and must be replaced by a measured calibration.
		fhicl::Atom<double> hpgeCalibrationA{
		    fhicl::Name("hpgeCalibrationA"),
		    fhicl::Comment("HPGe calibration slope [keV/ADC]"),
		    1.022};
		fhicl::Atom<double> hpgeCalibrationB{
		    fhicl::Name("hpgeCalibrationB"),
		    fhicl::Comment("HPGe calibration offset [keV]"),
		    48.8};
		fhicl::Atom<double> labrCalibrationA{
		    fhicl::Name("labrCalibrationA"),
		    fhicl::Comment("LaBr3 calibration slope [keV/ADC]"),
		    1.022};
		fhicl::Atom<double> labrCalibrationB{
		    fhicl::Name("labrCalibrationB"),
		    fhicl::Comment("LaBr3 calibration offset [keV]"),
		    48.8};

		// Detector resolution, the expected Gaussian peak width (the fit lets it move
		// by +-peakWidthTolerance around this):
		//   FWHM[keV] = sqrt(noise^2 + stat^2 * E + (drift * E)^2),  E in keV
		// noise: electronic noise [keV]; stat: charge/photon statistics [keV^1/2];
		// drift: dimensionless term (gain drift, non-proportionality, incomplete collection).
		// The set matching the detector identified from the fragments is used.
		// Defaults are literature values for intrinsic resolution and should be
		// replaced by values measured with the online readout.
		//   HPGe (coaxial, Fano ~0.1, 2.96 eV/pair): ~1.0 keV @ 122, ~1.9 keV @ 1332 keV
		fhicl::Atom<double> hpgeResolutionNoise{
		    fhicl::Name("hpgeResolutionNoise"),
		    fhicl::Comment("HPGe FWHM noise term [keV]"),
		    0.9};
		fhicl::Atom<double> hpgeResolutionStat{
		    fhicl::Name("hpgeResolutionStat"),
		    fhicl::Comment("HPGe FWHM statistical term [keV^1/2]"),
		    0.0405};
		fhicl::Atom<double> hpgeResolutionDrift{
		    fhicl::Name("hpgeResolutionDrift"),
		    fhicl::Comment("HPGe FWHM proportional term [-]"),
		    6.0e-4};
		//   LaBr3(Ce): ~3.8% @ 356, ~2.8% @ 662, ~2.1% @ 1332 keV
		fhicl::Atom<double> labrResolutionNoise{
		    fhicl::Name("labrResolutionNoise"),
		    fhicl::Comment("LaBr3 FWHM noise term [keV]"),
		    3.0};
		fhicl::Atom<double> labrResolutionStat{
		    fhicl::Name("labrResolutionStat"),
		    fhicl::Comment("LaBr3 FWHM statistical term [keV^1/2]"),
		    0.67};
		fhicl::Atom<double> labrResolutionDrift{
		    fhicl::Name("labrResolutionDrift"),
		    fhicl::Comment("LaBr3 FWHM proportional term [-]"),
		    0.010};
		fhicl::Atom<double> peakWidthTolerance{
		    fhicl::Name("peakWidthTolerance"),
		    fhicl::Comment("The fitted peak width may differ from the resolution model "
		                   "by up to this fraction (scanned in steps) for lines of at least "
		                   "20 sigma; weaker lines keep the model width. 0 fixes the width"),
		    0.2};

		// Low-energy tail of the line shape (incomplete charge collection, trapping,
		// pile-up): a fraction f(E) = tailFraction0 + tailFraction1 * E[MeV] of the line
		// counts follows a Gaussian convolved with an exponential of slope
		// tailSlope * sigma on the low side (so the tail length scales with the
		// width). f = 0 = pure Gaussian. Measure on source runs (tail free per line,
		// straight line through f vs E) and set per detector; the HPGe tail grows
		// with neutron damage, so re-measure periodically.
		fhicl::Atom<double> hpgeTailFraction0{
		    fhicl::Name("hpgeTailFraction0"),
		    fhicl::Comment("HPGe low-energy tail fraction at E = 0; f(E) must stay in [0,1) "
		                   "over the spectrum"),
		    0.0};
		fhicl::Atom<double> hpgeTailFraction1{
		    fhicl::Name("hpgeTailFraction1"),
		    fhicl::Comment("HPGe low-energy tail fraction change per MeV"),
		    0.0};
		fhicl::Atom<double> hpgeTailSlope{
		    fhicl::Name("hpgeTailSlope"),
		    fhicl::Comment("HPGe low-energy tail slope, in units of the peak sigma (>= 0.2)"),
		    1.5};
		fhicl::Atom<double> labrTailFraction0{
		    fhicl::Name("labrTailFraction0"),
		    fhicl::Comment("LaBr3 low-energy tail fraction at E = 0; f(E) must stay in [0,1) "
		                   "over the spectrum"),
		    0.0};
		fhicl::Atom<double> labrTailFraction1{
		    fhicl::Name("labrTailFraction1"),
		    fhicl::Comment("LaBr3 low-energy tail fraction change per MeV"),
		    0.0};
		fhicl::Atom<double> labrTailSlope{
		    fhicl::Name("labrTailSlope"),
		    fhicl::Comment("LaBr3 low-energy tail slope, in units of the peak sigma (>= 0.2)"),
		    1.5};

		// N_mu(line) = net * pileupCorrection /
		//              (geometricAcceptance * algorithmEfficiency * efficiencyXXX * yieldXXX)
		// All of geometricAcceptance, algorithmEfficiency, efficiencyXXX and yieldXXX are
		// probabilities in (0, 1] and are divided out. pileupCorrection (>= 1) multiplies.
		// geometricAcceptance, algorithmEfficiency and pileupCorrection are BEAM-mode
		// corrections only: in SOURCE mode the source sits in front of the detector
		// and they are fixed at 1 (the configured values are ignored).
		fhicl::Atom<double> geometricAcceptance{
		    fhicl::Name("geometricAcceptance"),
		    fhicl::Comment("Fraction of emitted photons reaching the detector, (0,1]; "
		                   "BEAM only (1 in SOURCE)"),
		    1.0e-9};
		fhicl::Atom<double> algorithmEfficiency{
		    fhicl::Name("algorithmEfficiency"),
		    fhicl::Comment("Online zero-suppression / pulse-finding efficiency, (0,1]; "
		                   "BEAM only (1 in SOURCE)"),
		    1.0};
		fhicl::Atom<double> pileupCorrection{
		    fhicl::Name("pileupCorrection"),
		    fhicl::Comment(
		        "Multiplicative pileup correction, >= 1; BEAM only (1 in SOURCE)"),
		    1.0};
		fhicl::Atom<double> yield347{
		    fhicl::Name("yield347"),
		    fhicl::Comment(
		        "Al 2p->1s muonic X-ray (347 keV) emission probability per stopped muon"),
		    0.798};
		fhicl::Atom<double> yield1809{
		    fhicl::Name("yield1809"),
		    fhicl::Comment("Al 1809 keV gamma emission probability per stopped muon"),
		    0.51};
		fhicl::Atom<double> efficiency347{
		    fhicl::Name("efficiency347"),
		    fhicl::Comment("Full-energy-peak detection efficiency at 347 keV, (0,1]"),
		    1.0};
		fhicl::Atom<double> efficiency1809{
		    fhicl::Name("efficiency1809"),
		    fhicl::Comment("Full-energy-peak detection efficiency at 1809 keV, (0,1]"),
		    1.0};
		// SOURCE mode: N(line) = net / (efficiencyXXX * yieldXXX) is the number of
		// source decays seen by the detector (no acceptance, algorithm or pileup
		// correction). The efficiencies default to 1, so by default N = net / yield.
		fhicl::Atom<double> yieldCs137{
		    fhicl::Name("yieldCs137"),
		    fhicl::Comment("Cs-137 661.7 keV emission probability per decay (SOURCE)"),
		    0.851};
		fhicl::Atom<double> yieldEu152{
		    fhicl::Name("yieldEu152"),
		    fhicl::Comment("Eu-152 344.3 keV emission probability per decay (SOURCE)"),
		    0.2659};
		fhicl::Atom<double> efficiencyCs137{
		    fhicl::Name("efficiencyCs137"),
		    fhicl::Comment("Full-energy-peak detection efficiency at 661.7 keV, (0,1]"),
		    1.0};
		fhicl::Atom<double> efficiencyEu152{
		    fhicl::Name("efficiencyEu152"),
		    fhicl::Comment("Full-energy-peak detection efficiency at 344.3 keV, (0,1]"),
		    1.0};
	};
	// One line of a line set. const char* (not std::string) so tables can be constexpr.
	struct LineSpec
	{
		const char* name;
		double      energy;
	};
	using Parameters = art::EDAnalyzer::Table<Config>;
	explicit STMSpectrumProducer(Parameters const& p);
	void analyze(art::Event const& e) override;
	void endJob() override;

  private:
	struct PeakFit
	{
		std::string name;
		double      energy = 0;
		bool        found  = false;
		std::string status = "NO_DATA";
		double      mean = 0, sigma = 0, area = 0;
		double      expectedSigma = 0;  // from the resolution model; sigma is fitted
		double      tailFraction  = 0;  // low-energy tail fraction used for this line
		bool        widthFitted   = false;  // the width was scanned (strong line)
		double      amplitude = 0, centroidError = 0, chi2 = 0, chi2Ndf = 0;
	};
	// Background local to one line, fitted together with the peak (fitLine):
	//   model(x) = g(x) * (p0 + p1*t),  t = (x - centreADC) / halfWidthADC
	// where g = max(1, global background model) in BEAM and 1 in the modes without
	// a global model. p2, p3 stay 0 (kept so the JSON and the pages' cubic
	// formula are unchanged).
	struct LocalBackground
	{
		bool                 valid    = false;
		int                  firstBin = 0, lastBin = -1;  // fitted region (inclusive)
		int                  nFitBins  = 0;  // bins used (outside the line exclusions)
		double               centreADC = 0.0, halfWidthADC = 1.0;
		static constexpr int kParameters                   = 4;
		double               p[kParameters]                = {};
		double               cov[kParameters][kParameters] = {};
		double               chi2Ndf                       = 0.0;
		std::vector<double>  basis;  // kParameters per bin of the region: g*t^k
		std::vector<double>  model;  // per bin of the region
	};
	struct LineResult
	{
		PeakFit         fit;
		LocalBackground local;
		// "joint_fit": net is the fitted line area (all counts of the line shape,
		// tail included); gross/background are the counts and fitted background in
		// the +-integrationSigma window, for reference.
		std::string     backgroundMethod = "none";
		int             lowBin = 0, highBin = -1;
		double      gross = 0, background = 0, net = 0, netError = 0, significance = 0;
		double      contribution      = 0,
		            contributionError = 0;  // per-line N_mu estimate and its error
		bool        significant       = false;
		std::string status            = "NO_DATA";
	};
	// Global bremsstrahlung continuum, per bin:
	//   model = fill * (amplitude * <1 / (exp(b1 * E) + b2)> + constant)
	// E in MeV, <> the average over the filled ADC range of the bin, fill the
	// filled fraction of the bin (bin 0 has no height 0, the last bin stops at
	// adcMax). Fitted by Poisson likelihood above backgroundFitMinEnergy with the
	// beam lines excluded.
	struct BackgroundFit
	{
		std::vector<double> model;
		double              amplitude = 0.0, b1PerMeV = 0.0, b2 = 0.0, constant = 0.0;
		double              chi2Ndf = 0.0, fitMinKeV = 0.0, fitMaxKeV = 0.0;
		int                 nFitBins  = 0;
		bool                converged = false;
	};
	struct NmuEstimate
	{
		double value = 0.0, error = 0.0;
		int    nLines = 0;
	};
	Config          cfg_;
	LineMode        mode_;
	// The 3 slots of the line set of each detector (0 HPGe, 1 LaBr), see
	// kIdxNorm1/Check/Norm2; the same set for both except in BACKGROUND mode.
	const LineSpec* lineSets_[2] = {};
	const LineSpec* lineSet() const { return lineSets_[activeChannel_ == 1 ? 1 : 0]; }
	// No global bremsstrahlung model: every line has its own local background.
	bool localFitsOnly() const { return mode_ != LineMode::BEAM; }
	// Energies kept out of the background fits: the 3 lines plus other strong lines
	// of the active set that are not fitted (e.g. Co-60 1173 keV, other Eu-152 lines).
	// Per detector: lines kept out of the background fits.
	std::vector<double> excludedSets_[2];
	std::vector<double> const& excludedEnergies() const
	{ return excludedSets_[activeChannel_ == 1 ? 1 : 0]; }
	double              normYield_[2]      = {};  // slots kIdxNorm1, kIdxNorm2
	double              normEfficiency_[2] = {};
	// Corrections applied in nmuFactor: the fcl values in BEAM, 1 in SOURCE.
	double      acceptance_ = 1.0, algorithmEfficiency_ = 1.0, pileupCorrection_ = 1.0;
	const char* modeName() const;
	// One producer instance serves both detectors: every detector whose fragments
	// arrive gets its own histograms and counters, and its own snapshot files under
	// normalization/<detector>/. Channel 0 = HPGe, 1 = LaBr (detectorChannel()).
	// Rough baseline diagnostic: histograms of the RAW samples and of consecutive
	// sample differences of the non-prescaled RAW windows (prescaled windows carry
	// no samples), indexed by the uint16 bit pattern of the int16 value.
	struct BaselineAccum
	{
		std::vector<uint64_t> samples, diffs;
		uint64_t              windows = 0, prescaledWindows = 0, nSamples = 0;
		void                  allocate()
		{
			samples.assign(65536, 0);
			diffs.assign(65536, 0);
		}
		void clear()
		{
			std::fill(samples.begin(), samples.end(), 0);
			std::fill(diffs.begin(), diffs.end(), 0);
			windows = prescaledWindows = nSamples = 0;
		}
		void add(BaselineAccum const& o)
		{
			for(size_t i = 0; i < samples.size() && i < o.samples.size(); ++i)
			{
				samples[i] += o.samples[i];
				diffs[i] += o.diffs[i];
			}
			windows += o.windows;
			prescaledWindows += o.prescaledWindows;
			nSamples += o.nSamples;
		}
	};
	struct BaselineStats
	{
		bool   valid = false;
		double median = 0, spread = 0, fastNoise = 0;  // ADC; spread and noise as sigma
		double lowFraction = 0, highFraction = 0;      // beyond median -+ 5 fast noise
		// ADC code occupancy by code mod 4 in the baseline core, relative to uniform
		// (1 = all codes equally wide): the ADC's differential non-linearity
		std::array<double, 4> codeOccupancy{};
		double                dnlMaxDeviation = 0;  // max |occupancy - 1|
	};
	static BaselineStats baselineStats(BaselineAccum const&);
	void                 writeBaselineJson(std::ostream&, int ch) const;
	static void          writeBaselineStatsJson(std::ostream&, BaselineStats const&);

	struct ChannelData
	{
		BaselineAccum         baseRun, baseSubrun;
		std::vector<uint64_t> runHist, subrunHist;
		uint64_t              runOverflow = 0, subrunOverflow = 0;
		uint64_t              runZero = 0, subrunZero = 0;
		uint64_t              runMalformed = 0, subrunMalformed = 0;
		bool                  seenInRun = false;  // sent a recognised fragment this run
	};
	static constexpr int                  kNumChannels = 2;
	std::array<ChannelData, kNumChannels> channels_;
	// Detector whose spectrum is being analysed and written: selects the
	// resolution used by the fits. Set by endThisSubRun before each writeJson.
	int activeChannel_ = -1;
	// Run and subrun are common to both detectors (same events, same markers).
	int  currentRun_ = -1, currentSubrun_ = -1;
	bool subrunHasData_ = false;  // any detector delivered PH data this subrun

	struct Resolution
	{
		double noise = 0.0, stat = 0.0, drift = 0.0;
	};
	Resolution      resolution() const;  // of activeChannel_
	// E[keV] = a * ADC + b of detector ch (0 HPGe, 1 LaBr3), from the fcl.
	std::array<double, 2> calibrationA_{}, calibrationB_{};
	double          fwhmKeV(double energy) const;
	double          expectedSigmaADC(double energy, double a) const;
	// Low-energy tail fraction of activeChannel_ for a line of this energy [keV].
	double          tailFraction(double energy) const;
	// Line shape of activeChannel_: fraction of a line at centroid c (ADC) with
	// Gaussian width sigma (ADC) and tail fraction f that falls in bin `bin`.
	double lineFraction(int bin, double binWidth, double c, double sigma, double f) const;
	// ADC below the centroid the line's tail reaches (0 without a tail).
	double          tailReachADC(double sigma, double f) const;
	BackgroundFit   fitGlobalBackground(const std::vector<uint64_t>&,
	                                    double a,
	                                    double b) const;
	LineResult      integrateLine(const std::vector<uint64_t>&,
	                              PeakFit const&,
	                              LocalBackground const& local) const;
	// Every mode: line shape + g * (p0 + p1 t) fitted together in the line's
	// window; g = max(1, global) when global is given (BEAM), else 1.
	LineResult              fitLine(const std::vector<uint64_t>&,
	                                LineSpec const&            spec,
	                                double                     a,
	                                double                     b,
	                                const std::vector<double>* global) const;
	std::vector<LineResult> makeLines(const std::vector<uint64_t>&,
	                                  double               a,
	                                  double               b,
	                                  BackgroundFit const& background) const;
	double                  nmuFactor(double energy) const;
	NmuEstimate assignNmu(std::vector<LineResult>& lines, bool calibrationValid) const;
	void        computeSpectrumDiagnostics(const std::vector<uint64_t>&   histogram,
	                                       const std::vector<LineResult>& lines,
	                                       const BackgroundFit&           background,
	                                       std::vector<double>&           residuals,
	                                       std::vector<double>&           fftPower,
	                                       double&                        chi2,
	                                       double&                        chi2Ndf) const;
	void        writeSpectrumJson(std::ofstream&                 out,
	                              const std::vector<uint64_t>&   histogram,
	                              const std::vector<LineResult>& lines,
	                              const BackgroundFit&           background,
	                              bool                           calibrationValid,
	                              double                         a,
	                              double                         b,
	                              const std::string&             calibrationStatus) const;
	void        endThisSubRun();
	void        resetSubrun();
	void        writeJson(int                          ch,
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
	                      uint64_t                     subrunMalformed);
	std::string outputPath(int ch, int run, int subrun) const;
};
}  // namespace ots
#endif
