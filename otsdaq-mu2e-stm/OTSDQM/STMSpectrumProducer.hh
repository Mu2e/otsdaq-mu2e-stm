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
	enum class LineMode : int
	{
		BEAM   = 0,
		SOURCE = 1
	};

	struct Config
	{
		fhicl::Atom<int> mode{
		    fhicl::Name("mode"),
		    fhicl::Comment("Line set for spectrum fits and normalization: 0 = BEAM "
		                   "(347/844/1809 keV), 1 = SOURCE (Cs-137 662, Co-60 1332, "
		                   "Eu-152 344 keV; Co-60 does not contribute to normalization)"),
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
		fhicl::Atom<double> significanceThreshold{fhicl::Name("significanceThreshold"),
		                                          5.0};
		fhicl::Atom<double> backgroundFitMinEnergy{
		    fhicl::Name("backgroundFitMinEnergy"),
		    fhicl::Comment("Lowest energy [keV] used by the global background fit. Bins "
		                   "below (threshold roll-off) get the extrapolated model"),
		    60.0};

		// Fixed source calibration E[keV] = calibrationA * ADC + calibrationB.
		// Beam lines only validate it; it is never refitted online.
		fhicl::Atom<double> calibrationA{
		    fhicl::Name("calibrationA"),
		    fhicl::Comment("Source calibration slope [keV/ADC]"),
		    1.022};
		fhicl::Atom<double> calibrationB{
		    fhicl::Name("calibrationB"),
		    fhicl::Comment("Source calibration offset [keV]"),
		    48.8};

		// Detector resolution, used to fix the Gaussian peak width (it is not floated):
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
		double      amplitude = 0, centroidError = 0, chi2 = 0, chi2Ndf = 0;
	};
	// Background local to one beam line, fitted to the bins around it that are
	// clear of every beam line:
	//   model(x) = g(x) * (p0 + p1*t + p2*t^2 + p3*t^3),  t = (x - centreADC) / halfWidthADC
	// where g = max(1, global background model). The global constant+exponential
	// only has to get the overall shape; the cubic factor takes up the local
	// deviation (a constant+exponential cannot describe a bremsstrahlung continuum
	// over 40-3000 keV, which biased the wide LaBr lines).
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
		std::string     backgroundMethod = "none";  // "local_fit" or "sideband"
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
	const LineSpec* lines_;  // the 3 slots of the active set, see kIdxNorm1/Check/Norm2
	// Energies kept out of the background fits: the 3 lines plus other strong lines
	// of the active set that are not fitted (e.g. Co-60 1173 keV, other Eu-152 lines).
	std::vector<double> excludedEnergies_;
	double              normYield_[2]      = {};  // slots kIdxNorm1, kIdxNorm2
	double              normEfficiency_[2] = {};
	// Corrections applied in nmuFactor: the fcl values in BEAM, 1 in SOURCE.
	double      acceptance_ = 1.0, algorithmEfficiency_ = 1.0, pileupCorrection_ = 1.0;
	const char* modeName() const;
	// One producer instance serves both detectors: every detector whose fragments
	// arrive gets its own histograms and counters, and its own snapshot files under
	// normalization/<detector>/. Channel 0 = HPGe, 1 = LaBr (detectorChannel()).
	struct ChannelData
	{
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
	double          fwhmKeV(double energy) const;
	double          expectedSigmaADC(double energy, double a) const;
	BackgroundFit   fitGlobalBackground(const std::vector<uint64_t>&,
	                                    double a,
	                                    double b) const;
	PeakFit         findPeak(const std::vector<uint64_t>&,
	                         double               energy,
	                         const std::string&   name,
	                         double               a,
	                         double               b,
	                         BackgroundFit const& background) const;
	LocalBackground fitLocalBackground(const std::vector<uint64_t>&,
	                                   double               energy,
	                                   double               a,
	                                   double               b,
	                                   BackgroundFit const& global) const;
	LineResult      integrateLine(const std::vector<uint64_t>&,
	                              PeakFit const&,
	                              LocalBackground const& local) const;
	// SOURCE mode: Gaussian + linear background per line, no global background.
	LineResult              fitSourceLine(const std::vector<uint64_t>&,
	                                      LineSpec const& spec,
	                                      double          a,
	                                      double          b) const;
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
