#include "ceres.hpp"
#include <algorithm>
#include <cmath>
#include <complex>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
constexpr double pi = 3.14159265358979323846;
void require(bool condition,const std::string& description) {
    if (!condition) throw std::runtime_error(description);
}
std::vector<float> render(ceres::Synth& synth,std::size_t frames) {
    std::vector<float> output(frames);
    for (auto& sample : output) {
        sample=synth.process();
        require(std::isfinite(sample),"Output must be finite");
    }
    return output;
}
double rms(const std::vector<float>& samples) {
    double sum=0;
    for (float x : samples) sum+=x*x;
    return std::sqrt(sum/std::max<std::size_t>(1,samples.size()));
}
ceres::Patch sinePatch() {
    auto p=ceres::preset("init");
    p.saw=p.pulse=p.noise=0; p.sine=1;
    p.ampAttack=.001; p.ampSustain=1; p.ampRelease=.03;
    // Nominal boards without free-running drift: these contracts check the
    // design laws; the shipping board tolerances and drift have their own
    // (BoardToleranceTests.cpp).
    p.boardPitchTolerance=p.boardFilterTolerance=p.boardEnvelopeTolerance=0;
    p.driftCents=0;
    return p;
}
std::complex<double> response(const std::vector<double>& impulse,double f,double fs) {
    std::complex<double> result=0;
    for (std::size_t i=0;i<impulse.size();++i)
        result+=impulse[i]*std::polar(1.0,-2*pi*f*static_cast<double>(i)/fs);
    return result;
}
// Reference damping at the printed IG00156 endpoints, Q 5 at VQ 0V and Q .5
// at VQ 10V (SM1 printed p.19), interpolated geometrically in VQ: the
// exponential Q law chosen by ear on 2026-10-20 (vcf-q-law). Until then these
// fixtures used the linear d=2-1.8r. Resonance r is 1-VQ/10.
double printedQDamping(double resonance) {
    const double vq=10*(1-resonance);
    return (1/5.)*std::pow((1/.5)/(1/5.),vq/10);
}
std::complex<double> physicalFilter(double f,double rate,double omega,double damping,
    double sourceConductance,double referenceConductance,bool highPass) {
    // Physical source and feedback branch currents, independent of the DSP's
    // canonical state elimination. The external voltage source enters as 2Ys.
    const std::complex<double> s(0,2*rate*std::tan(pi*f/rate));
    const auto ys=sourceConductance*s*1e-6/(sourceConductance+s*1e-6);
    const double gReference=referenceConductance+1/33e3+1/1.2e6;
    const double gmQ=damping*gReference/2-1/1.2e6;
    const auto d=ys+1/33e3+1/1.2e6+s*180e-12;
    const auto n=gmQ+1/1.2e6+s*180e-12;
    const auto denominator=d*(s*s+omega*omega)+2*omega*n*s;
    // Since 1.1.7 the low-pass output is the LP node less `decramp` of the HP
    // node (OtaSvf::nonlinearGain in ceres.cpp): the same two node voltages,
    // so the branch-current equations still give both terms.
    const double t=std::atan(omega/(2*rate));
    const double stageDamping=damping*gReference/(sourceConductance+1/33e3+1/1.2e6);
    const double decramp=.69*t*t/(1+.63*stageDamping*stageDamping*t*t+.18*t*t*t*t);
    const auto numerator=highPass ? s*s : omega*omega-decramp*s*s;
    return 2.0*ys*numerator/denominator;
}
void parametersAndConstruction() {
    ceres::Patch p;
    require(!ceres::setParameter(p,"bogus",1),"Unknown parameter rejected");
    require(!ceres::setParameter(p,"volume",std::numeric_limits<double>::quiet_NaN()),"NaN rejected");
    require(ceres::setParameter(p,"lp_resonance",2) && p.lpResonance==1,"Range clamps");
    for (double fs : {0.0,7999.0,500000.0,std::numeric_limits<double>::infinity()}) {
        bool threw=false;
        try { ceres::Synth invalid(fs); } catch (const std::invalid_argument&) { threw=true; }
        require(threw,"Invalid sample rate rejected");
    }
    bool threw=false;
    try { (void)ceres::preset("unknown"); } catch (const std::invalid_argument&) { threw=true; }
    require(threw,"Unknown preset rejected");
}
void circuitResponse() {
    constexpr double fs=48000,fc=1000,amplitude=1e-5;
    const double omega=2*fs*std::tan(pi*fc/fs);
    // Longer impulses capture the ~0.9Hz source-capacitor tail. Covers the
    // LP path and all three enabled-waveform HP source-load cases.
    for (int branches : {1,2,3,4})
        for (double resonance : {0.0,.5,1.0}) for (bool highPass : {false,true}) {
            const double gs=branches/150e3;
            const double referenceGs=(highPass ? 3:1)/150e3;
            const auto impulse=ceres::filterImpulse(fs,fc,resonance,highPass,262144,amplitude,gs,referenceGs);
            for (double f : {.3,1.0,5.0,50.0,250.0,1000.0,4000.0,12000.0}) {
                const auto expected=physicalFilter(f,fs,omega,printedQDamping(resonance),gs,referenceGs,highPass);
                const auto observed=response(impulse,f,fs)/amplitude;
                require(std::abs(observed-expected)<2e-6,
                        "Coupled source/Q capacitor response differs from physical branch-current equations");
            }
        }
    const auto lp=ceres::filterImpulse(192000,2000,0,false,262144,amplitude);
    const double slope=20*std::log10(std::abs(response(lp,16000,192000)/response(lp,8000,192000)));
    require(slope < -11 && slope > -13,"LP intermediate-band slope must remain near -12 dB/oct");
    const auto lowLp=ceres::filterImpulse(fs,5,1,false,262144,amplitude);
    const auto lowHp=ceres::filterImpulse(fs,5,1,true,262144,amplitude);
    require(std::abs(response(lowLp,0,fs)/amplitude)<1e-6,
            "Physical1uF source capacitor must remove LP DC transmission");
    require(std::abs(response(lowHp,0,fs)/amplitude)<1e-6,
            "Coupled source and integrator paths must preserve HP zero DC gain");
    const double floor=1/(2*pi*1.5e-9*4.7e6);
    require(std::abs(response(lowLp,floor,fs)/amplitude-
        physicalFilter(floor,fs,2*pi*floor,.2,1/150e3,1/150e3,false))<1e-5,
        "Fixed-resistor floor must retain both physical coupling capacitors without artificial gm");
    const auto highQ=ceres::filterImpulse(192000,10000,1,false,262144,amplitude);
    require(std::abs(response(highQ,8000,192000))>std::abs(response(highQ,10000,192000))*1.4,
            "Feedback RC must shift high-frequency resonance below the integrator frequency");
    for (double gs : {1e-320,1e-300,1.0}) {
        const auto impulse=ceres::filterImpulse(fs,fc,.5,false,1024,.001,gs);
        require(std::all_of(impulse.begin(),impulse.end(),[](double x) { return std::isfinite(x); }),
                "Diagnostic source conductance endpoints must avoid intermediate normalization overflow");
    }
    for (double gs : {0.0,-1.0,2.0,std::numeric_limits<double>::infinity()}) {
        bool threw=false;
        try { (void)ceres::filterImpulse(fs,fc,0,false,16,amplitude,gs); }
        catch (const std::invalid_argument&) { threw=true; }
        require(threw,"Invalid source conductance must be rejected by the circuit diagnostic");
        threw=false;
        try { (void)ceres::filterImpulse(fs,fc,0,false,16,amplitude,1/150e3,gs); }
        catch (const std::invalid_argument&) { threw=true; }
        require(threw,"Invalid reference conductance must be rejected by the circuit diagnostic");
    }
}

void physicalCascade() {
    constexpr double fs=96000,hp=300,lp=7000,amplitude=1e-5;
    const double wh=2*fs*std::tan(pi*hp/fs),wl=2*fs*std::tan(pi*lp/fs);
    // Independent expected VCA trim from the conditional broad-pass .8:1
    // target, explicitly downstream of BOTH nonlinear stages.
    const double hpGain=2/(150e3*(3/150e3+1/33e3+1/1.2e6));
    const double lpGain=2/(150e3*(1/150e3+1/33e3+1/1.2e6));
    const double calibration=.8/(hpGain*lpGain);
    for (unsigned branches : {2u,3u,4u}) for (double resonance : {0.0,.5,1.0}) {
        const auto impulse=ceres::filterCascadeImpulse(fs,hp,lp,resonance,.5,
            branches,262144,amplitude,1);
        for (double f : {20.0,100.0,300.0,1000.0,4000.0,8000.0}) {
            const auto expected=physicalFilter(f,fs,wh,printedQDamping(resonance),branches/150e3,3/150e3,true)
                *physicalFilter(f,fs,wl,printedQDamping(.5),1/150e3,1/150e3,false)*calibration/double(branches);
            require(std::abs(response(impulse,f,fs)/amplitude-expected)<3e-6,
                "Production cascade must preserve physical mixer gain, fixed Q current and interstage units");
        }
    }
    const auto small=ceres::filterCascadeImpulse(fs,hp,lp,.8,.6,3,8192,.001,1);
    const auto scaled=ceres::filterCascadeImpulse(fs,hp,lp,.8,.6,3,8192,.000125,8);
    for (std::size_t i=0;i<small.size();++i)
        require(std::abs(small[i]-8*scaled[i])<1e-12,
            "Shared voltage scale must preserve equivalent nonlinear trajectories");
    for (unsigned branches : {0u,1u,5u}) {
        bool threw=false;
        try { (void)ceres::filterCascadeImpulse(fs,hp,lp,0,0,branches,16); }
        catch (const std::invalid_argument&) { threw=true; }
        require(threw,"Invalid physical mixer branch count rejected");
    }
    for (double drive : {0.0,std::numeric_limits<double>::denorm_min(),.049,8.01,
                         std::numeric_limits<double>::quiet_NaN()}) {
        bool threw=false;
        try { (void)ceres::filterCascadeImpulse(fs,hp,lp,0,0,3,16,.001,drive); }
        catch (const std::invalid_argument&) { threw=true; }
        require(threw,"Invalid cascade drive rejected without underflowing its shared voltage scale");
    }
}

void fixedConductanceModulation() {
    // Independent electrical identity: gm scales with exp(CV), while the
    // parallel 4.7Mohm input path is fixed. For the same note/oscillator,
    // key modulation must equal a manual change of gm at middle C, even
    // during an envelope sweep. The comparison exercises actual voices.
    constexpr double capacitance=1.5e-9, resistance=4.7e6;
    const double fixedHz=1/(2*pi*capacitance*resistance);
    for (int note : {36,48,60,72,84}) for (bool zeroGm : {false,true}) {
        auto tracking=ceres::preset("init");
        // Below the PANEL lever's 0V floor (gm 62.5Hz) at every key, so the
        // shared cutoff rows' diodes stay off and the rows answer the EG
        // linearly whatever the cutoff: key tracking and a static gm change
        // then see the same row rise. Above it a static cutoff also sets the
        // row diode's bias, which key tracking does not.
        tracking.hpCutoff=zeroGm ? 5 : 30;
        tracking.lpCutoff=zeroGm ? 10 : 35;
        tracking.hpResonance=.4; tracking.lpResonance=.7;
        tracking.filterInitial=-2; tracking.filterPeak=3;
        tracking.filterAttack=.015; tracking.filterDecay=.12;
        tracking.hpEnvelopeScale=.2; tracking.lpEnvelopeScale=.8;
        tracking.drive=.05;
        // A board's rank residual bends a cutoff change, which is lever volts
        // on the Vfc bus, but not Kv's gm: the key/cutoff equivalence is
        // nominal (BoardToleranceTests.cpp holds the spread on every key).
        tracking.boardFilterTolerance=0;
        auto fixed=tracking; fixed.keyTrack=0;
        const double keyRatio=std::pow(2.0,(note-60)/12.0);
        const auto electrical=[&](double totalHz) {
            const double gmAtC=std::max(0.0,2*pi*capacitance*totalHz-1/resistance);
            return (gmAtC*keyRatio+1/resistance)/(2*pi*capacitance);
        };
        fixed.hpCutoff=electrical(tracking.hpCutoff);
        fixed.lpCutoff=electrical(tracking.lpCutoff);
        ceres::Synth modulated(48000,51), equivalent(48000,51);
        modulated.setPatch(tracking); equivalent.setPatch(fixed);
        modulated.noteOn(note); equivalent.noteOn(note);
        const auto a=render(modulated,4096),b=render(equivalent,4096);
        double difference=0;
        for (std::size_t i=0;i<a.size();++i)
            difference=std::max(difference,std::abs(double(a[i])-b[i]));
        require(difference<2e-8,
                "Keyboard and envelope CV must scale gm without modulating the fixed feed resistance");
        if (zeroGm)
            require(std::abs(fixed.hpCutoff-fixedHz)<1e-12,
                    "Zero variable gm must retain the fixed integrator rate at every key CV");
    }
    // An EG voltage shift must be absorbed by the opposite gm calibration
    // shift. Both envelopes have identical span/duration and differ by one
    // volt throughout the attack. This isolates EG from keyboard tracking.
    auto a=ceres::preset("init");
    a.keyTrack=0; a.hpCutoff=30; a.lpCutoff=60;
    a.hpResonance=.4; a.lpResonance=.7; a.drive=.05;
    a.filterInitial=-2; a.filterPeak=2; a.filterAttack=.3;
    a.hpEnvelopeScale=.2; a.lpEnvelopeScale=.8;
    a.boardFilterTolerance=a.boardEnvelopeTolerance=0; // nominal EG octaves per volt
    auto b=a; b.filterInitial+=1; b.filterPeak+=1;
    // The volt also lifts the shared cutoff rows under all four boards. Both
    // cutoffs sit below the lever's 0V floor, where the rows are linear, so
    // that rise is a constant the calibration absorbs too; the rows
    // themselves are checked in Ceres.sound_path_circuit_contracts.
    const auto rowRise=[&](const ceres::Patch& p) {
        ceres::Synth s(48000,71);s.setPatch(p);s.noteOn(60);s.process();return s.modulationState();
    };
    const auto low=rowRise(a), high=rowRise(b);
    b.hpCutoff=fixedHz+(a.hpCutoff-fixedHz)*std::pow(2.0,-a.hpEnvelopeScale-(high.hpBus-low.hpBus));
    b.lpCutoff=fixedHz+(a.lpCutoff-fixedHz)*std::pow(2.0,-a.lpEnvelopeScale-(high.lpBus-low.lpBus));
    ceres::Synth first(48000,71), shifted(48000,71);
    first.setPatch(a); shifted.setPatch(b);
    first.noteOn(60); shifted.noteOn(60);
    const auto x=render(first,4096), y=render(shifted,4096);
    double difference=0;
    for (std::size_t i=0;i<x.size();++i)
        difference=std::max(difference,std::abs(double(x[i])-y[i]));
    require(difference<2e-8,
            "An EG voltage offset must change only gm, preserving the fixed feed-current path");
}
void deterministicAndReset() {
    ceres::Synth a(48000,123),b(48000,123),different(48000,124);
    auto p=ceres::preset("brass1"); p.ampAttack=.001;
    a.setPatch(p); b.setPatch(p); different.setPatch(p);
    for (int n : {48,55,60,64}) { a.noteOn(n); b.noteOn(n); different.noteOn(n); }
    const auto original=render(a,4096);
    require(original==render(b,4096),"Same seed and events must reproduce exactly");
    require(original!=render(different,4096),"Different free-running phases must affect audio");
    a.reset();
    for (int n : {48,55,60,64}) a.noteOn(n);
    require(original==render(a,4096),"Reset must restore deterministic initial conditions");
}
void masterPitchRouting() {
    auto ranged=ceres::preset("init");
    require(ceres::setParameter(ranged,"tune_cents",-501) && ranged.tuneCents==-500,
            "Master PITCH lower nominal endpoint must clamp to -500 cents");
    require(ceres::setParameter(ranged,"tune_cents",701) && ranged.tuneCents==700,
            "Master PITCH upper nominal endpoint must clamp to +700 cents");
    require(!ceres::setParameter(ranged,"tune_cents",std::numeric_limits<double>::infinity()) &&
            ranged.tuneCents==700,"Nonfinite master tuning must be rejected without mutation");
    constexpr double capacitance=1.5e-9, resistance=4.7e6;
    const double floor=1/(2*pi*capacitance*resistance);
    for (double cents : {-500.0,-100.0,100.0,700.0})
        for (double tracking : {0.0,.5,1.0}) for (int note : {48,60,72})
            for (bool zeroGm : {false,true}) {
                auto tuned=ceres::preset("init");
                tuned.tuneCents=cents; tuned.keyTrack=tracking;
                // Below the lever's 0V floor (gm 62.5Hz) at every PITCH, where
                // the shared rows answer the EG linearly whatever the cutoff
                // (see fixedConductanceModulation).
                tuned.hpCutoff=zeroGm ? 5 : 30; tuned.lpCutoff=zeroGm ? 5 : 60;
                tuned.hpResonance=.4; tuned.lpResonance=.7; tuned.drive=.05;
                tuned.filterInitial=-2; tuned.filterPeak=3; tuned.filterAttack=.015;
                tuned.filterDecay=.12; tuned.hpEnvelopeScale=.2; tuned.lpEnvelopeScale=.8;
                // A trimmed board's residual depends on Kv and TRANSPOSE
                // separately, and its rank residual bends a cutoff change but
                // not Kv's gm: both equivalences are nominal.
                tuned.boardPitchTolerance=tuned.boardFilterTolerance=0;
                auto equivalent=tuned;
                equivalent.tuneCents=0;
                equivalent.octave=cents/1200; // Separate FT path gives the same VCO pitch.
                const auto electrical=[&](double totalHz) {
                    const double variableGm=std::max(0.0,2*pi*capacitance*totalHz-1/resistance);
                    return (variableGm*std::exp2(cents/1200)+1/resistance)/(2*pi*capacitance);
                };
                equivalent.hpCutoff=electrical(tuned.hpCutoff);
                equivalent.lpCutoff=electrical(tuned.lpCutoff);
                ceres::Synth actual(48000,73),expected(48000,73);
                actual.setPatch(tuned); expected.setPatch(equivalent);
                actual.noteOn(note); expected.noteOn(note);
                const auto a=render(actual,4096),b=render(expected,4096);
                double difference=0;
                for (std::size_t i=0;i<a.size();++i)
                    difference=std::max(difference,std::abs(double(a[i])-b[i]));
                require(difference<2e-8,
                        "Master PITCH must scale shared variable gm independently of engineering keyboard slope");
                if (zeroGm)
                    require(std::abs(equivalent.hpCutoff-floor)<1e-12,
                            "Master PITCH must not change the fixed-resistor integrator floor");
            }
    // The shared noise source removes the oscillator from the signal path,
    // allowing direct observation of which pitch controls enter the filters.
    auto plain=ceres::preset("init");
    plain.saw=plain.pulse=plain.sine=0; plain.noise=.8;
    plain.hpCutoff=200; plain.lpCutoff=1800;
    plain.hpResonance=.7; plain.lpResonance=.5; plain.ampAttack=.001;
    auto local=plain;
    local.octave=1; local.vibratoCents=100; local.pressureVibrato=100;
    local.voiceSpreadCents=30; local.driftCents=20;
    auto master=plain; master.tuneCents=300;
    ceres::Synth reference(48000,90),oscillatorOnly(48000,90),sharedPitch(48000,90);
    reference.setPatch(plain); oscillatorOnly.setPatch(local); sharedPitch.setPatch(master);
    for (auto* synth : {&reference,&oscillatorOnly,&sharedPitch}) {
        synth->pressure(.7); synth->noteOn(60);
    }
    const auto a=render(reference,8192),b=render(oscillatorOnly,8192),c=render(sharedPitch,8192);
    require(a==b,"Transpose, vibrato, drift and spread must not retune the filter path");
    double difference=0;
    for (std::size_t i=0;i<a.size();++i) difference=std::max(difference,std::abs(double(a[i])-c[i]));
    require(difference>1e-4,"Master PITCH must audibly retune the filters even with a noise-only source");
}
void outputCouplingResponse() {
    // Independent bilinear RC impulse solution: h[0]=1/(1+g), then a
    // geometric negative tail. Component values come from the M/PRA sheets;
    // the line cap sees LO's 5260 ohm beside HO's 560 ohm and 10k load.
    const double taus[]={100000*1e-6,127000*1e-6,
                         (1000+4*47000)*4.7e-6,5260.*10560/(5260+10560)*33e-6};
    for (double fs : {100.0,32000.0,192000.0,1536000.0})
        for (unsigned stage=0;stage<4;++stage) {
            const double g=1/(2*fs*taus[stage]),a=(1-g)/(1+g);
            const auto impulse=ceres::outputCouplingImpulse(stage,fs,4096);
            require(std::abs(impulse[0]-1/(1+g))<1e-14,
                    "Physical output coupling must retain positive instantaneous feedthrough");
            for (std::size_t n=1;n<impulse.size();++n) {
                const double expected=-2*g/((1+g)*(1+g))*std::pow(a,double(n-1));
                require(std::abs(impulse[n]-expected)<1e-13,
                        "Output capacitor impulse must match independent RC solution");
            }
        }
    // Long observation at a diagnostic rate covers all four physical decays
    // without assuming a fixed number of host frames is sufficient silence.
    constexpr double fs=1000;
    for (unsigned stage=0;stage<4;++stage) {
        const auto frames=static_cast<std::size_t>(std::ceil(12*taus[stage]*fs));
        const auto impulse=ceres::outputCouplingImpulse(stage,fs,frames);
        double dc=0;
        for (double sample : impulse) dc+=sample;
        require(std::abs(dc)<7e-6,"Each output coupling must reject DC after twelve time constants");
        for (double f : {.1,1.0,10.0,100.0}) {
            const std::complex<double> s(0,2*fs*std::tan(pi*f/fs));
            const auto expected=s*taus[stage]/(1.0+s*taus[stage]);
            require(std::abs(response(impulse,f,fs)-expected)<7e-6,
                    "Output coupling AC gain/phase must follow its physical RC values");
        }
    }
    for (double rate : {0.0,99.0,1536001.0,std::numeric_limits<double>::infinity()}) {
        bool threw=false;
        try { (void)ceres::outputCouplingImpulse(0,rate,16); }
        catch (const std::invalid_argument&) { threw=true; }
        require(threw,"Invalid output coupling probe rate rejected");
    }
    bool threw=false;
    try { (void)ceres::outputCouplingImpulse(4,48000,16); }
    catch (const std::invalid_argument&) { threw=true; }
    require(threw,"Unknown output coupling stage rejected");
}
void outputLifecycleAndPolarity() {
    auto p=sinePatch(); p.saw=1; p.drive=.05; p.volume=.1;
    ceres::Synth held(48000,1),stolen(48000,1);
    for (auto* synth : {&held,&stolen}) {
        synth->setPatch(p);
        for (int i=0;i<4;++i) synth->noteOn(60);
        synth->sustain(true);
        for (int i=0;i<4;++i) synth->noteOff(60);
        render(*synth,12000);
    }
    // Re-key the oldest pedal-held board (key up) to the SAME note, VCF EG
    // fixed at zero. Until 2026-10-20 a full-sustain board sat exactly at the
    // peak, so this re-key was a no-op and the audio could be compared
    // whole. The VCA-EG's aligned VR17 floor (CS-60 p.38) holds S=10V .2V
    // below the 10V peak, so the G1 edge now starts a real attack from the
    // retained charge. Check the histories directly instead: every board's
    // oscillator phase and VCF EG are untouched, and exactly one board's amp
    // capacitor moves up from its held charge rather than restarting.
    stolen.noteOn(60);
    render(held,1); render(stolen,1);
    const auto kept=held.allVoiceState(), moved=stolen.allVoiceState();
    unsigned retriggered=0;
    for (std::size_t i=0;i<kept.size();++i) {
        require(kept[i].oscillatorPhase==moved[i].oscillatorPhase &&
                kept[i].filterEnvelope==moved[i].filterEnvelope,
                "Voice stealing must preserve oscillator and VCF EG histories");
        if (kept[i].ampEnvelope==moved[i].ampEnvelope) continue;
        ++retriggered;
        require(std::abs(kept[i].ampEnvelope-.98)<1e-4 && moved[i].ampEnvelope>kept[i].ampEnvelope &&
                moved[i].ampEnvelope<=1,"Re-keyed board attacks from its retained held charge");
    }
    require(retriggered==1,"Voice stealing re-keys exactly one board");

    p=sinePatch();
    ceres::Synth warm(48000,1),cleared(48000,1);
    for (auto* synth : {&warm,&cleared}) { synth->setPatch(p); render(*synth,24000); }
    cleared.allSoundOff(); // Retains the same oscillator phase, clears capacitors.
    warm.noteOn(60); cleared.noteOn(60);
    const auto a=render(warm,1024),b=render(cleared,1024);
    double difference=0;
    for (std::size_t i=0;i<a.size();++i) difference=std::max(difference,std::abs(double(a[i])-b[i]));
    require(difference>1e-5,"Idle physical boards must continue charging their pre-VCA coupling capacitors");
    warm.allSoundOff();
    require(rms(render(warm,1024))==0,"Panic must clear every output coupling and FIR history exactly");

    // Independent absolute phase reference: first SplitMix64 unit value for
    // seed 1, the WSC sine on that phase, and the symmetric FIR's 124-sample
    // delay. The final-of-four output phase is 3, hence 121 internal samples
    // delay. Physical RC phase at 440Hz is small; an omitted line inversion
    // changes this correlation's sign. No old renderer is needed by this
    // native test. Since 2026-10-20 the WSC sine is the differential-pair
    // shaper tanh(k*tri)/tanh(k), k=1.4020, on the folded ramp: its 1.36%
    // THD alone caps the correlation with a pure cosine at .99991, and with
    // the RC phase it measures .99987, under the bound; against the shaped
    // waveform it is .99997 (an ideal sine is cos(2*pi*phase), which the
    // previous engine met at .99999). The reference follows the waveform.
    // Since 1.1.7 the waves pass EdgeLevel (ceres.cpp) on the way: minimum
    // phase, two zeros at z=5-sqrt(24), so it leads by 2z/(1-z)=.2247
    // internal samples at 440Hz. The bound is tight enough to see that 1.2us,
    // so the reference carries it.
    ceres::Synth sign(48000,1); p.volume=.01; sign.setPatch(p); sign.noteOn(69);
    constexpr std::size_t start=96000;
    render(sign,start);
    const auto audio=render(sign,4800);
    double cross=0,energy=0,referenceEnergy=0;
    // Independent absolute phase reference: first SplitMix64 Uniform() value for
    // seed 1, the WSC sine on that phase, ...
    for (std::size_t i=0;i<audio.size();++i) {
        const double phase=.5665615751722809+440*(double(start+i)-(121.0-.2247)/4)/48000;
        const double tri=2*std::abs(1-2*(phase-std::floor(phase)))-1;
        const double reference=std::tanh(1.4020*tri)/std::tanh(1.4020);
        cross+=audio[i]*reference; energy+=audio[i]*audio[i]; referenceEnergy+=reference*reference;
    }
    require(cross/std::sqrt(energy*referenceEnergy)<-.9999,
            "Documented final dry-line inversion must reverse the WSC sine polarity");
}
void allocationAndTails() {
    ceres::Synth s;
    auto p=sinePatch(); s.setPatch(p);
    for (int n : {48,52,55,60,64}) { s.noteOn(n); render(s,64); }
    require(s.activeVoices()==4,"Exactly four voices after fifth note");
    s.noteOff(64); render(s,2000);
    require(s.activeVoices()==4,"Note-off for the unstored fifth key must not release another pitch");
    for (int n : {48,52,55,60}) s.noteOff(n);
    const auto beginning=render(s,1000);
    const auto early=render(s,15000);
    require(rms(beginning)>1e-4,"Release has an audible tail");
    require(s.activeVoices()==0,"Release eventually frees all four voices");
    require(rms(std::vector<float>(early.end()-1000,early.end()))>1e-5,
            "Zero active envelopes must not truncate the physical output bus tail");
    // Observe twelve .8883s bus time constants, preserving the original
    // silence threshold. The old .333s window is insufficient for this RC.
    const auto end=render(s,static_cast<std::size_t>(48000*12*4.7e-6*(1000+4*47000))-15000);
    require(rms(std::vector<float>(end.end()-1000,end.end()))<1e-5,"Output capacitor tail eventually becomes silent");
    s.noteOn(60); s.noteOn(60); s.noteOff(60); render(s,6000);
    require(s.activeVoices()==1,"Repeated note-off releases one matching voice");
    s.noteOff(60); render(s,6000);
    require(s.activeVoices()==0,"Second repeated note-off releases remaining voice");
}
void sustainAndPanic() {
    ceres::Synth a(48000,12),b(48000,12);
    auto p=sinePatch(); p.pressureVolume=.7;
    for (auto* s : {&a,&b}) {
        s->setPatch(p); s->pressure(.65); s->pitchBend(3); s->sustain(true);
        s->noteOn(60); render(*s,2000); s->allNotesOff(); render(*s,6000);
        require(s->activeVoices()==1,"All Notes Off honors pedal");
        s->allSoundOff();
        require(s->activeVoices()==0 && rms(render(*s,128))==0,"All Sound Off immediately silences FIR and voices");
    }
    // Explicitly restore expected controller values only on the reference.
    b.pressure(.65); b.pitchBend(3); b.sustain(true);
    a.noteOn(62); b.noteOn(62);
    require(render(a,2000)==render(b,2000),"All Sound Off preserves pitch and pressure controllers");
    a.noteOff(62); b.noteOff(62);
    render(a,6000); render(b,6000);
    require(a.activeVoices()==1,"All Sound Off preserves pedal controller");
    a.sustain(false); render(a,6000);
    require(a.activeVoices()==0,"Pedal up releases latched voice");
}
void globalReleaseEnvelope() {
    ceres::Patch parameter;
    require(parameter.globalRelease==0,"Global release defaults to no extension");
    for (const auto& name : ceres::presetNames())
        require(ceres::preset(name).globalRelease==0,"Factory presets retain zero global override");
    require(ceres::setParameter(parameter,"global_release",-1) && parameter.globalRelease==0,
            "Global release clamps negative values to bypass");
    require(ceres::setParameter(parameter,"global_release",31) && parameter.globalRelease==30,
            "Global release shares the engineering 30s time bound");
    require(!ceres::setParameter(parameter,"global_release",std::numeric_limits<double>::infinity()) &&
            parameter.globalRelease==30,"Nonfinite global release setter leaves the patch unchanged");
    require(!ceres::setParameter(parameter,"global_release",std::numeric_limits<double>::quiet_NaN()),
            "NaN global release is rejected");
    for (double fs : {48000.,192000.}) for (bool swap : {false,true}) {
        auto base=ceres::preset("init");
        base.ampAttack=base.filterAttack=.01;
        base.ampDecay=.1; base.filterDecay=.13; base.ampSustain=.63;
        base.filterInitial=-1.5; base.filterPeak=2;
        base.ampRelease=swap ? .4 : .04;
        base.filterRelease=swap ? .04 : .4;
        for (double global : {0.,.01,.2,.7}) for (bool filter : {false,true}) {
            auto p=base; p.globalRelease=global;
            const double selected=filter ? p.filterRelease : p.ampRelease;
            const double expectedTime=global>selected ? global : selected;
            // VCA IL carries the aligned -.2V VR17 floor (CS-60 p.38): -.02.
            const double target=filter ? p.filterInitial : -.02;
            const auto off=static_cast<std::size_t>(std::lround(.03*fs));
            const auto n=static_cast<std::size_t>(std::lround(.15*expectedTime*fs));
            const std::vector<ceres::EnvelopeGate> gates={{0,true},{off,false}};
            const auto observed=ceres::envelopeTrace(fs,p,filter,off+n,gates);
            const auto unchanged=ceres::envelopeTrace(fs,base,filter,off+n,gates);
            require(std::equal(observed.begin(),observed.begin()+off,unchanged.begin()),
                    "Global release must not change held-note attack/decay");
            const double expected=target+(observed[off-1]-target)*
                std::exp(-std::log(1000.0)*n/(fs*expectedTime));
            require(std::abs(observed.back()-expected)<2e-11,
                    "Amp/filter release must obey independent RC decay to zero/IL with the selected slower time");
            if (global<=selected)
                require(observed==unchanged,"Shorter global release cannot shorten the selected release");
        }
        auto invalid=base; invalid.globalRelease=std::numeric_limits<double>::quiet_NaN();
        require(ceres::envelopeTrace(fs,invalid,false,4000,{{0,true},{1000,false}})==
                ceres::envelopeTrace(fs,base,false,4000,{{0,true},{1000,false}}),
                "Direct nonfinite Patch global release falls back to zero");
    }
}
void globalReleaseProduction() {
    for (double fs : {48000.,96000.}) {
        auto selected=ceres::preset("flute");
        selected.ampRelease=.03; selected.filterRelease=.3;
        auto global=selected; global.globalRelease=.12;
        auto manual=selected; manual.ampRelease=.12;
        ceres::Synth a(fs,53),b(fs,53),held(fs,53);
        a.setPatch(global); b.setPatch(manual); held.setPatch(selected);
        for (int note : {48,55,60,64}) {
            a.noteOn(note); b.noteOn(note); held.noteOn(note);
            const auto x=render(a,1000);
            require(x==render(b,1000) && x==render(held,1000),
                    "All four held voices must ignore the global release override");
        }
        a.noteOff(48); b.noteOff(48); a.noteOff(60); b.noteOff(60);
        require(render(a,2000)==render(b,2000),
                "Global release audio equals independently extended amp/filter controls");
        // The physical selector can change while a capacitor is discharging.
        // Compare the live global setting with the same piecewise explicit
        // release values, retaining the already charged states in both synths.
        global.globalRelease=.6; manual.ampRelease=manual.filterRelease=.6;
        a.setPatch(global); b.setPatch(manual);
        require(render(a,3000)==render(b,3000),
                "Live extension must preserve active voice/capacitor histories");
        global.globalRelease=.08; manual.ampRelease=.08; manual.filterRelease=.3;
        a.setPatch(global); b.setPatch(manual);
        a.noteOff(55); b.noteOff(55); a.noteOff(64); b.noteOff(64);
        require(render(a,5000)==render(b,5000),
                "Live global shortening restores each selected release independently");
    }
}
void globalReleasePedalLifecycle() {
    auto p=sinePatch(); p.ampRelease=.01; p.globalRelease=.1;
    ceres::Synth pedal(48000,31),reference(48000,31);
    pedal.setPatch(p); reference.setPatch(p);
    pedal.noteOn(60); reference.noteOn(60);
    require(render(pedal,2000)==render(reference,2000),"Pedal test starts from identical state");
    pedal.sustain(true); pedal.noteOff(60); pedal.allNotesOff();
    require(render(pedal,3000)==render(reference,3000),
            "MIDI pedal still holds gates; global release is not pedal hold");
    pedal.sustain(false); reference.noteOff(60);
    require(render(pedal,2000)==render(reference,2000) && pedal.activeVoices()==1,
            "Pedal-up starts the extended release rather than the short selected release");
    render(pedal,16000); render(reference,16000);
    require(pedal.activeVoices()==0 && reference.activeVoices()==0,
            "Global release eventually retires amplitude envelopes without a gate latch");
    p.globalRelease=.2; pedal.setPatch(p); render(pedal,128);
    require(pedal.activeVoices()==0,"Extending global release must not resurrect an Idle envelope");
    pedal.allSoundOff();
    require(rms(render(pedal,128))==0,"Panic clears the extended release and output histories exactly");
    pedal.reset();
    ceres::Synth fresh(48000,31); fresh.setPatch(p);
    pedal.noteOn(62); fresh.noteOn(62);
    require(render(pedal,2000)==render(fresh,2000),"Reset retains patch global release and restores seeded state");
    pedal.noteOff(62); fresh.noteOff(62);
    require(render(pedal,2000)==render(fresh,2000) && pedal.activeVoices()==1,
            "Global patch release persists across panic/reset");
}
void velocityAndRates() {
    auto p=sinePatch();
    ceres::Synth soft(48000,1),hard(48000,1);
    soft.setPatch(p); hard.setPatch(p);
    soft.noteOn(69,.1); hard.noteOn(69,1);
    require(render(soft,2048)==render(hard,2048),"Hardware-default response must ignore velocity");
    for (double fs : {8000.0,44100.0,48000.0,96000.0}) {
        ceres::Synth s(fs,1); s.setPatch(p); s.noteOn(69);
        render(s,static_cast<std::size_t>(fs*.05));
        const auto audio=render(s,static_cast<std::size_t>(fs*.05));
        std::vector<double> crossings;
        for (std::size_t i=1;i<audio.size();++i)
            if (audio[i-1]<=0 && audio[i]>0)
                crossings.push_back(static_cast<double>(i)-audio[i]/(audio[i]-audio[i-1]));
        require(crossings.size()>10,"Sine must contain expected periodic signal");
        const double frequency=fs*(crossings.size()-1)/(crossings.back()-crossings.front());
        require(std::abs(frequency-440)<.15,"Pitch must be independent of host sample rate");
    }
}
void waveformRelationships() {
    // Actual rendered voices, same free-running phase and envelope. Opening
    // the filters makes their remaining 440 Hz phase rotation small. This
    // catches a wrong WSC saw inversion or an unrelated sine phase clock.
    // Public solo/both-on recordings support constructive audio saw/pulse
    // fundamentals; this does not infer absolute chip-pin voltage polarity.
    const auto fundamental=[](int wave) {
        ceres::Synth s(48000,321);
        auto p=sinePatch(); p.saw=wave==0; p.pulse=wave==1; p.sine=wave==2;
        p.hpCutoff=5; p.lpCutoff=20000; p.drive=.05; p.volume=.1;
        s.setPatch(p); s.noteOn(69); render(s,4096);
        const auto audio=render(s,4800); // exactly 44 cycles at 440 Hz
        std::complex<double> value=0;
        for (std::size_t i=0;i<audio.size();++i)
            value+=static_cast<double>(audio[i])*std::polar(1.0,-2*pi*440*i/48000);
        return value;
    };
    const auto saw=fundamental(0),pulse=fundamental(1),sine=fundamental(2);
    const auto relativePulse=saw*std::conj(pulse)/(std::abs(saw)*std::abs(pulse));
    const auto relativeSine=saw*std::conj(sine)/(std::abs(saw)*std::abs(sine));
    require(relativePulse.real()>.99,"Recorded saw/pulse audio fundamentals reinforce at nominal equal source levels");
    require(std::abs(relativeSine.real())<.15 && std::abs(relativeSine.imag())>.98,
            "Folded-triangle sine is approximately in quadrature with saw fundamental");
}
void envelopeAttackShape() {
    constexpr double fs=48000,attack=.12;
    constexpr std::size_t attackFrames=5760;
    for (double headroom : {.0001,.01,.4,1.0,100000.0}) {
        auto p=sinePatch(); p.ampAttack=p.filterAttack=attack;
        p.ampAttackHeadroom=p.filterAttackHeadroom=headroom;
        p.ampSustain=.3; p.filterInitial=-2.5; p.filterPeak=3;
        for (bool filter : {false,true}) {
            const auto trace=ceres::envelopeTrace(fs,p,filter,attackFrames+8,{{0,true}});
            const double initial=filter ? p.filterInitial : -.02; // VCA-EG VR17 floor, CS-60 p.38
            const double peak=filter ? p.filterPeak : 1;
            // Closed-form circuit solution at elapsed attack fractions,
            // independent of the sample-by-sample implementation.
            for (double fraction : {.25,.5,.75}) {
                const auto frame=static_cast<std::size_t>(attackFrames*fraction)-1;
                const double progress=(1+headroom)*(-std::expm1(-std::log1p(1/headroom)*fraction));
                const double expected=initial+(peak-initial)*progress;
                require(std::abs(trace[frame]-expected)<2e-9,"RC attack must match normalized closed-form shape");
            }
            require(trace[attackFrames-2]<peak,"Attack must not finish before its specified duration");
            require(std::abs(trace[attackFrames-1]-peak)<2e-9,"Headroom must preserve nominal attack duration");
            if (headroom==100000) {
                const double midpoint=(trace[attackFrames/2-1]-initial)/(peak-initial);
                require(std::abs(midpoint-.5)<2e-6,"Large headroom must converge stably to linear attack");
            }
        }
    }
    auto p=sinePatch(); p.ampAttack=.12; p.ampAttackHeadroom=.4;
    p.ampRelease=.2;
    constexpr std::size_t offFrame=1440,retriggerFrame=2880;
    const auto retriggered=ceres::envelopeTrace(fs,p,false,9000,
        {{0,true},{offFrame,false},{retriggerFrame,true}});
    const double heldCharge=retriggered[retriggerFrame-1];
    require(heldCharge>.05,"Retrigger test must retain nontrivial capacitor charge");
    require(retriggered[retriggerFrame]>heldCharge && retriggered[retriggerFrame]-heldCharge<.001,
            "Retrigger must continue from capacitor charge without resetting it");
    // Headroom is relative to the IL-to-peak span, now from the -.02 floor.
    const double target=1+p.ampAttackHeadroom*1.02;
    const double rate=std::log1p(1/p.ampAttackHeadroom)/p.ampAttack;
    const double expected=target-(target-heldCharge)*std::exp(-rate/fs);
    require(std::abs(retriggered[retriggerFrame]-expected)<1e-12,"Retrigger follows same RC target from stored voltage");
    p.filterInitial=-3;
    const auto initial=ceres::envelopeTrace(fs,p,true,2000,{{1000,true}});
    require(initial[0]==-3 && initial[999]==-3,"Untriggered filter envelope must remain at IL");
    require(initial[1000]>-3 && initial[1000]<-2.9,"Filter first attack must start continuously from IL");
}
void envelopeCurrentLimit() {
    constexpr double fs=48000,attack=.12,headroom=.01;
    constexpr std::size_t attackFrames=5760;
    auto p=sinePatch(); p.ampAttack=p.filterAttack=attack;
    p.ampAttackHeadroom=p.filterAttackHeadroom=headroom;
    p.filterInitial=-2; p.filterPeak=3;
    for (double saturation : {.001,.05,.4,10.0}) {
        p.ampAttackSaturation=p.filterAttackSaturation=saturation;
        for (bool filter : {false,true}) {
            const auto trace=ceres::envelopeTrace(fs,p,filter,attackFrames+8,{{0,true}});
            const double initial=filter ? p.filterInitial : -.02; // VCA-EG VR17 floor, CS-60 p.38
            const double peak=filter ? p.filterPeak : 1;
            const double span=peak-initial,vs=saturation*span,target=peak+headroom*span;
            require(trace[attackFrames-2]<peak,"Current-limited attack must not finish early");
            require(std::abs(trace[attackFrames-1]-peak)<2e-9,"Current-limit mode must preserve attack duration");
            for (double fraction : {.25,.5,.75}) {
                const auto frame=static_cast<std::size_t>(attackFrames*fraction)-1;
                if (saturation>=.05) {
                    // Direct finite-argument closed form independent of the
                    // stable log-domain recurrence used in the audio core.
                    const double startY=(1+headroom)/saturation;
                    const double endY=headroom/saturation;
                    const double k=std::log(std::sinh(startY)/std::sinh(endY))/attack;
                    const double expected=target-vs*std::asinh(std::sinh(startY)*std::exp(-k*attack*fraction));
                    require(std::abs(trace[frame]-expected)<3e-9,"Current-limit trace must match exact closed form");
                    const double numericalSlope=(trace[frame+1]-trace[frame-1])*fs*.5;
                    const double circuitSlope=k*vs*std::tanh((target-trace[frame])/vs);
                    require(std::abs(numericalSlope-circuitSlope)<2e-5*std::max(1.0,std::abs(circuitSlope)),
                            "Current-limit trace must satisfy differential-pair ODE");
                } else {
                    const double progress=(trace[frame]-initial)/span;
                    require(std::abs(progress-fraction)<1e-6,"Strong current limit must approach linear ramp");
                }
            }
        }
    }
    p.ampAttackSaturation=10;
    const auto weak=ceres::envelopeTrace(fs,p,false,attackFrames,{{0,true}});
    p.ampAttackSaturation=0;
    const auto rc=ceres::envelopeTrace(fs,p,false,attackFrames,{{0,true}});
    double maxDifference=0;
    for (std::size_t i=0;i<rc.size();++i) maxDifference=std::max(maxDifference,std::abs(rc[i]-weak[i]));
    require(maxDifference<.0006,"Weak current saturation must converge toward existing RC law");
    p.ampAttackSaturation=.4; p.ampRelease=.2;
    constexpr std::size_t retriggerFrame=2880;
    const auto retrigger=ceres::envelopeTrace(fs,p,false,9000,{{0,true},{1440,false},{retriggerFrame,true}});
    const double charge=retrigger[retriggerFrame-1];
    // Span 1.02 from the VCA-EG's -.02 VR17 floor (CS-60 p.38); k is in
    // span-normalized units and does not change.
    const double target=1+headroom*1.02,vs=.4*1.02;
    const double k=std::log(std::sinh((1+headroom)/.4)/std::sinh(headroom/.4))/attack;
    const double expected=target-vs*std::asinh(std::sinh((target-charge)/vs)*std::exp(-k/fs));
    require(charge>.05 && std::abs(retrigger[retriggerFrame]-expected)<1e-12,
            "Current-limited retrigger must retain capacitor charge");
    p.ampAttackHeadroom=100000; p.ampAttackSaturation=.001;
    const auto extreme=ceres::envelopeTrace(fs,p,false,attackFrames,{{0,true}});
    // Linear ramp from the -.02 VCA-EG floor to the peak: midpoint .49.
    require(std::abs(extreme[attackFrames/2-1]-.49)<2e-9 && std::abs(extreme.back()-1)<2e-9,
            "Large target and strong current limit must avoid cancellation");
    require(ceres::setParameter(p,"amp_attack_saturation",.000001) && p.ampAttackSaturation==.001,
            "Positive saturation must clamp to supported minimum");
    require(ceres::setParameter(p,"amp_attack_saturation",0) && p.ampAttackSaturation==0,
            "Zero saturation must retain exact legacy RC mode");
}
void factoryEnvelopeTiming() {
    // Flute CVs independently transcribed from Yamaha's preset table, then
    // taken down to the T-board pin by its 1S1555, solved here by bisection
    // on the node equation rather than by the engine's fixed-point pass.
    constexpr double fs=48000;
    const auto pin=[](double ideal) {
        if (ideal<=0) return ideal;
        const double vt=1.75*25.85e-3;
        double low=0,high=ideal;
        for (int i=0;i<200;++i) {
            const double mid=(low+high)/2;
            ((10-vt*std::log(mid/(10e3*2.52e-9)))*ideal/10>mid ? low : high)=mid;
        }
        return (low+high)/2;
    };
    // Release CVs then pass the SUB-board sustain-control follower (SM2 p.8:
    // 10k+1k into a 2SC458, 10k to -15V; VBE .67V at 2mA, hFE 283), solved
    // by bisection. Before 2026-10-20 this fixture fed the bare lever CV to
    // the pin law, which omitted that follower.
    const auto follower=[](double lever) {
        double low=lever-2,high=lever;
        for (int i=0;i<200;++i) {
            const double mid=(low+high)/2, emitter=(mid+15)/10e3;
            (mid>lever-emitter/284*11e3-(.67+25.85e-3*std::log(emitter/2e-3)) ? high : low)=mid;
        }
        return (low+high)/2;
    };
    const auto p=ceres::preset("flute");
    for (bool filter : {false,true}) {
        const double nominalA=std::pow(10,-.3*pin(filter ? 3.57 : 3.13));
        const double nominalD=10*std::pow(10,-.3*pin(filter ? 1.64 : 0.0));
        const double nominalR=10*std::pow(10,-.3*follower(pin(filter ? 7.35 : 7.19)));
        const double initial=filter ? p.filterInitial : -.02; // VCA-EG VR17 floor, CS-60 p.38
        const double peak=filter ? p.filterPeak : 1;
        const double sustained=filter ? 0 : p.ampSustain-.02;
        const auto attackFrames=static_cast<std::size_t>(std::ceil(nominalA*fs));
        const auto decayFrames=static_cast<std::size_t>(std::lround(nominalD*fs));
        const auto off=attackFrames+decayFrames;
        const auto releaseFrames=static_cast<std::size_t>(std::lround(nominalR*fs));
        const auto trace=ceres::envelopeTrace(fs,p,filter,off+releaseFrames,{{0,true},{off,false}});
        const auto quarter=static_cast<std::size_t>(nominalA*fs*.25);
        const double expected=(1-std::exp(-5.0*quarter/(nominalA*fs)))/(1-std::exp(-5.0));
        require(std::abs((trace[quarter-1]-initial)/(peak-initial)-expected)<1e-10,
                "Factory attack must follow the normalized five-RC trajectory");
        require(trace[attackFrames-2]<peak && std::abs(trace[attackFrames-1]-peak)<1e-10,
                "Factory attack must retain the documented peak time");
        const double decayRatio=(trace[off-1]-sustained)/(peak-sustained);
        require(std::abs(decayRatio-std::exp(-5.0*decayFrames/(nominalD*fs)))<1e-10,
                "Factory decay must leave exp(-5) of its deviation at nominal duration");
        const double releaseRatio=(trace.back()-initial)/(trace[off-1]-initial);
        require(std::abs(releaseRatio-std::exp(-5.0*releaseFrames/(nominalR*fs)))<1e-10,
                "Factory release must follow the same five-RC convention");
    }
    auto manual=ceres::preset("init");
    manual.ampAttack=.001; manual.ampSustain=1; manual.ampRelease=.1;
    require(manual.ampAttackHeadroom==.01 && manual.filterAttackHeadroom==.01,
            "Engineering attack defaults must remain unchanged");
    const auto manualTrace=ceres::envelopeTrace(fs,manual,false,5760,{{0,true},{960,false}});
    // T60 is the capacitor's settling toward its target, which carries the
    // VCA-EG's -.02 VR17 floor (CS-60 p.38); the gain closes below zero.
    require(std::abs((manualTrace.back()+.02)/(manualTrace[959]+.02)-.001)<1e-12,
            "Explicit engineering release must retain its T60 contract");
}
void filterEnvelopeCoupling() {
    const ceres::Patch manual;
    require(manual.hpEnvelopeScale==1 && manual.lpEnvelopeScale==1,
            "Engineering patches must retain direct-octave envelope defaults");
    for (const auto& name : ceres::presetNames()) {
        if (name=="init") continue;
        const auto p=ceres::preset(name);
        const double fixedHz=1/(2*pi*1.5e-9*4.7e6);
        require(p.hpCutoff>fixedHz && p.lpCutoff>fixedHz,
                "Finite factory cutoff CV must retain nonzero gm and respond to envelope modulation");
        // Independent documented resistor ratio at the levers' printed
        // 1 oct/V (guide p.34, read at the 39k lever). Until 2026-10-20 this
        // divided out the provisional .7/.65 manual slopes instead.
        require(std::abs(p.hpEnvelopeScale-39000.0/220000.0)<1e-14,
                "Factory HP envelope must use 39k/220k relative coupling");
        require(std::abs(p.lpEnvelopeScale-39000.0/47000.0)<1e-14,
                "Factory LP envelope must use 39k/47k relative coupling");
    }
    auto p=ceres::preset("init"); p.filterInitial=-2; p.filterPeak=3;
    p.filterAttack=.03; p.pressureFilter=.4; p.filterLfo=.2;
    ceres::Synth inherited(48000,55),explicitScales(48000,55);
    inherited.setPatch(p);
    require(ceres::setParameter(p,"hp_envelope_scale",1) &&
            ceres::setParameter(p,"lp_envelope_scale",1),"Envelope scale parameter names accepted");
    explicitScales.setPatch(p);
    for (auto* s : {&inherited,&explicitScales}) { s->pressure(.6); s->noteOn(57); }
    require(render(inherited,2048)==render(explicitScales,2048),"Explicit unity scales preserve legacy patch behavior");
    p.hpEnvelopeScale=p.lpEnvelopeScale=0;
    auto flat=p; flat.filterInitial=flat.filterPeak=0;
    flat.hpEnvelopeScale=flat.lpEnvelopeScale=1;
    ceres::Synth disconnected(48000,55),zeroEnvelope(48000,55);
    disconnected.setPatch(p); zeroEnvelope.setPatch(flat);
    for (auto* s : {&disconnected,&zeroEnvelope}) { s->pressure(.6); s->noteOn(57); }
    require(render(disconnected,2048)==render(zeroEnvelope,2048),
            "Zero coupling must remove only EG modulation while preserving key/pressure/LFO paths");
}
void pwmSourceBehavior() {
    constexpr double fs=192000,frequency=1000;
    constexpr std::size_t period=192,frames=period*32;
    auto p=ceres::preset("init"); p.pwmDepth=0;
    for (double duty : {.5,.7,.9}) {
        p.pulseWidth=duty; p.resetMicroseconds=.1;
        const auto shortReset=ceres::oscillatorTrace(fs,frequency,p,period*4);
        p.resetMicroseconds=50;
        const auto longReset=ceres::oscillatorTrace(fs,frequency,p,period*4);
        double average=0;
        for (std::size_t i=0;i<period*4;++i) {
            require(shortReset[i].pulse==longReset[i].pulse,
                    "Conditioned WSC pulse edges must not track internal capacitor recharge slope");
            average-=longReset[i].pulse; // Comparator logical coordinate, before empirical audio-sign calibration.
        }
        require(std::abs(average/(period*4)-(2*duty-1))<1e-10,
                "Static comparator duty must preserve 50..90 percent range");
        require(shortReset[3].saw!=longReset[3].saw,
                "Reset-duration stress must alter the conditioned reset segment");
    }
    p.pulseWidth=.6; p.pwmDepth=.35; p.pwmRate=13; p.pwmPhase=.12;
    p.resetMicroseconds=50; // Magnifies the old moving-rising-edge defect.
    const auto modulated=ceres::oscillatorTrace(fs,frequency,p,frames);
    std::vector<double> rising,falling;
    for (std::size_t i=1;i<frames;++i) {
        const double before=-modulated[i-1].pulse,after=-modulated[i].pulse;
        if (before<=0 && after>0)
            rising.push_back(i-after/(after-before));
        if (before>=0 && after<0)
            falling.push_back(i-after/(after-before));
    }
    require(rising.size()>=31 && falling.size()>=31,"PWM probe must contain repeated transitions");
    for (double edge : rising)
        require(std::abs(edge-std::round(edge/period)*period)<1e-8,
                "Logical comparator rising edge must remain fixed to VCO period throughout PWM");
    double smallest=period,largest=0;
    for (double edge : falling) {
        const double withinCycle=std::fmod(edge,period);
        smallest=std::min(smallest,withinCycle); largest=std::max(largest,withinCycle);
    }
    require(largest-smallest>30,"PWM must move the logical comparator falling edge substantially");
    p.pulseWidth=.6; p.pwmDepth=.2; p.pwmRate=.05; p.pwmPhase=0;
    const auto zeroPhase=ceres::oscillatorTrace(fs,frequency,p,period);
    p.pwmPhase=.25;
    const auto quarterPhase=ceres::oscillatorTrace(fs,frequency,p,period);
    require(-zeroPhase[125].pulse<-.9 && -quarterPhase[125].pulse>.9,
            "PWM phase offset must apply immediately to the sine modulation");
    p.pwmPhase=1;
    const auto wholePhase=ceres::oscillatorTrace(fs,frequency,p,period);
    for (std::size_t i=0;i<period;++i)
        require(std::abs(zeroPhase[i].pulse-wholePhase[i].pulse)<1e-10,
                "PWM phase offset is periodic in one cycle");
    require(ceres::setParameter(p,"pwm_phase",.5090477) && p.pwmPhase==.5090477,
            "Recorded PWM phase alignment must be an accepted patch parameter");
    require(ceres::setParameter(p,"pwm_rate",222) && p.pwmRate==222,
            "PWM must support documented 222Hz endpoint");
    const auto funky=ceres::preset("funky1");
    // 2.33V is the table's ideal divider value; the pin it reaches is a
    // 1S1555 lower, solved here by bisection on the node equation.
    double low=0,high=2.33;
    for (int i=0;i<200;++i) {
        const double mid=(low+high)/2;
        ((10-1.75*25.85e-3*std::log(mid/(10e3*2.52e-9)))*2.33/10>mid ? low : high)=mid;
    }
    const double expected=.2*std::exp(std::log(222/.2)*(low+high)/20);
    require(std::abs(funky.pwmRate-expected)<1e-12,
            "Factory PWM rate must use sourced exponential VC1 calibration");
    require(std::abs(ceres::preset("electric_piano").pwmRate-.2)<1e-14,
            "Zero PWM speed CV must map to 0.2Hz");
}
void finiteAtExtremes() {
    ceres::Synth s(8000,987);
    auto p=ceres::preset("init");
    p.hpResonance=p.lpResonance=1; p.hpCutoff=19000; p.lpCutoff=20000;
    p.filterInitial=-12; p.filterPeak=12; p.filterAttack=.0001;
    p.ampAttack=.0001; p.drive=8; p.saw=p.pulse=p.sine=p.noise=1;
    p.pulseWidth=.9; p.pwmDepth=.4; p.pwmRate=50;
    s.setPatch(p); s.pitchBend(48);
    double peak=0;
    for (int i=0;i<16000;++i) {
        if (i%317==0) s.noteOn((i/317*13)%128);
        const double sample=s.process();
        require(std::isfinite(sample),"Extreme modulation must stay finite");
        peak=std::max(peak,std::abs(sample));
    }
    require(peak<2,"Physical output rail remains bounded");
    for (const auto& name : ceres::presetNames()) {
        s.setPatch(ceres::preset(name)); s.allSoundOff(); s.noteOn(60);
        render(s,256);
    }
}
void panelParameterRanges() {
    ceres::Patch p;
    require(ceres::setParameter(p,"ring_rate",0) && p.ringRate==.2,"Ring carrier lower bound");
    require(ceres::setParameter(p,"ring_rate",1000) && p.ringRate==220,"Ring carrier upper bound");
    require(ceres::setParameter(p,"ring_depth",20) && p.ringDepth==8,"Ring octave excursion bound");
    require(ceres::setParameter(p,"ring_mix",2) && p.ringMix==1,"Ring blend bound");
    require(ceres::setParameter(p,"ring_attack",0) && p.ringAttack==.001,"Ring attack bound");
    require(ceres::setParameter(p,"ring_decay",0) && p.ringDecay==.01,"Ring decay bound");
    require(ceres::setParameter(p,"lfo_waveform",2.7) && p.lfoWaveform==3,"SUB selector quantization");
    require(ceres::setParameter(p,"sustain_mode",1.7) && p.sustainMode==2,"Sustain selector quantization");
    require(ceres::setParameter(p,"sustain_mode",-100) && p.sustainMode==1,"Sustain selector lower bound");
    p.ringRate=std::numeric_limits<double>::quiet_NaN();
    p.ringDepth=std::numeric_limits<double>::infinity();
    p.lfoWaveform=std::numeric_limits<double>::quiet_NaN();
    ceres::Synth synth(8000,7);synth.setPatch(p);synth.process();
    require(synth.modulationState().ringFrequency==30,"Direct invalid ring controls use safe defaults");
}

void subOscillatorRoutes() {
    constexpr double fs=8000,rate=2;
    std::array<ceres::Synth,4> synths={ceres::Synth(fs,7),ceres::Synth(fs,7),
                                    ceres::Synth(fs,7),ceres::Synth(fs,7)};
    for(unsigned w=0;w<4;++w) {ceres::Patch p;p.lfoRate=rate;p.lfoWaveform=w;synths[w].setPatch(p);}
    for(unsigned n=0;n<5000;++n) {
        double values[4];
        for(unsigned w=0;w<4;++w) {synths[w].process();values[w]=synths[w].modulationState().sub;}
        const double phase=std::fmod((4*n+3)*rate/(4*fs),1.);
        require(std::abs(values[0]-std::sin(2*pi*phase))<2e-11,"SUB sine frequency and continuous phase");
        require(values[1]==-values[2],"SUB saws must be exact polar opposites");
        if(phase>.001 && phase<.999)
            require(std::abs(values[1]-(1-2*phase))<2e-11,"SUB down-saw slope");
        if((phase>.001 && phase<.499) || (phase>.501 && phase<.999))
            require(std::abs(values[3]-(phase<.5?1.:-1.))<2e-11,"SUB square polarity and duty");
    }
    ceres::Patch p;p.lfoWaveform=4;p.lfoRate=.05;
    ceres::Synth noise(fs,91),other(fs,91);noise.setPatch(p);
    p.lfoRate=100;p.noise=1;other.setPatch(p);
    // A held key keeps both engines from resting after a silent second,
    // which would pause the noise source this diagnostic reads.
    noise.noteOn(60);other.noteOn(60);
    double sum=0,sum2=0,cross=0,previous=0;
    for(unsigned n=0;n<20000;++n) {
        noise.process();other.process();const double x=noise.modulationState().sub;
        require(x==other.modulationState().sub,"SUB noise independent of Rate/audio NO mix");
        require(std::abs(x)<=15*(100./122)/1.5,"SUB noise stays within the loaded +/-15V limiter rails");
        if(n>2000){sum+=x;sum2+=x*x;cross+=x*previous;}
        previous=x;
    }
    // Independent reference: the continuous circuit simulated directly at
    // 6MHz with its own generator. One-pole Gaussian noise at the estimated
    // 3MHz/(1+1M/4.7k) bandwidth, the .047uF/100k pick-up coupling, IC11-2
    // slewing at an estimated 1V/us between +/-15V, then 22k||100k with .1uF
    // and the 100/122 divider, in 1.5V SUB units. 750 steps is 1/8000s.
    double expectedRms=0,expectedLag=0;
    {
        const double h=1/6e6,tc=1/(2*pi*3e6/(1+1e6/4.7e3));
        const double a=std::exp(-h/tc),g=std::sqrt(1-a*a),coupling=std::exp(-h/(100e3*.047e-6));
        const double rc=std::exp(-h/((22e3*100/122)*.1e-6)),slew=1e6*h;
        std::mt19937_64 generator(3);
        const auto uniform=[&]{return (static_cast<double>(generator()>>11)+.5)*0x1.0p-53;};
        constexpr unsigned lag=750;std::vector<double> history(lag);
        double x=0,pickup=0,limiter=0,smoothed=0,power=0,lagged=0;
        for(unsigned i=0;i<36000000;++i){
            // Box-Muller keeps the reference identical on every platform.
            const double gaussian=std::sqrt(-2*std::log(uniform()))*std::cos(2*pi*uniform());
            const double next=a*x+g*gaussian;pickup=coupling*(pickup+next-x);x=next;
            limiter=pickup<0 ? std::max(-15.,limiter-slew) : std::min(15.,limiter+slew);
            smoothed=rc*smoothed+(1-rc)*limiter;
            const double v=smoothed*(100./122)/1.5;double& old=history[i%lag];
            if(i>=600000){power+=v*v;lagged+=v*old;}
            old=v;
        }
        expectedRms=std::sqrt(power/(36000000-600000));expectedLag=lagged/power;
    }
    const double rms=std::sqrt(sum2/17999);
    require(std::abs(rms/expectedRms-1)<.1 && std::abs(sum/17999)<.1*expectedRms,"SUB noise has the limiter's loaded RC level");
    require(std::abs(cross/sum2-expectedLag)<.03,"Loaded1.8ms noise RC must smooth the slewed limiter at8kHz");
    // Selecting SUB alone must not change either the VCO waveform/PWM clock
    // or random draws when the three SUB destinations and touch vibrato are0.
    p=sinePatch();p.sine=0;p.pulse=1;p.pwmDepth=.2;p.pwmRate=7;p.lfoRate=29;
    std::vector<float> reference;
    for(unsigned w=0;w<5;++w) {
        ceres::Synth s(8000,3);p.lfoWaveform=w;s.setPatch(p);s.noteOn(60);
        auto x=render(s,2000);
        if(w==0)reference=x;else require(x==reference,"SUB shape must not replace independent PWM sine");
    }
    // All existing destinations, including pressure VCO, use selected SUB.
    for(unsigned route=0;route<4;++route) {
        p=sinePatch();p.saw=1;p.sine=.2;p.lfoRate=17;
        if(route==0)p.vibratoCents=70;
        if(route==1)p.filterLfo=2;
        if(route==2)p.tremolo=.8;
        if(route==3)p.pressureVibrato=70;
        ceres::Synth a(8000,4),b(8000,4);a.setPatch(p);p.lfoWaveform=3;b.setPatch(p);
        a.pressure(1);b.pressure(1);a.noteOn(60);b.noteOn(60);
        require(render(a,1500)!=render(b,1500),"Each SUB/touch destination must use the selected waveform");
    }
}

void ringEnvelopeAndKeyLedger() {
    constexpr double fs=8000,internal=fs*4;
    auto p=sinePatch();p.ringAttack=.02;p.ringDecay=.2;p.ringRate=10;p.ringDepth=2;
    ceres::Synth s(fs,9);s.setPatch(p);s.noteOn(60);
    for(unsigned n=1;n<=100;++n) {
        s.process();const auto state=s.modulationState();
        const double expected=1.01*(1-std::exp(-std::log(101.)*(n/fs)/p.ringAttack));
        require(std::abs(state.ringEnvelope-expected)<2e-13,"Ring RC attack must follow independent exponential solution");
        require(std::abs(state.ringFrequency-10*std::exp2(2*expected))<2e-11,"Ring depth controls frequency, not mix amplitude");
    }
    // Last key-up interrupts attack through the separately sourced fixed 2DT.
    // Derived here without the engine's helpers: 2DT is the 6.8k/3.3k
    // divider of +15V; the pin sheet's decay runs exponentially from 10s at
    // 0V to 10ms at 10V, as five-RC durations (T60 = duration*ln1000/5); the
    // PRA trim puts the attack at AT=5V at 31ms (CS-80 procedure, the same
    // circuit), where the pin sheet's 1s-to-1ms attack gives 31.6ms. 0.6.0
    // read that trim at 10V (14.50s T60); the untrimmed pin-sheet law gives
    // .4678s T60.
    const double initial=s.modulationState().ringEnvelope;s.noteOff(60);
    const double twoDt=15*3300./(6800+3300);
    const double trim=.031/(1*std::pow(.001/1,5/10.));
    const double release=trim*10*std::pow(.010/10,twoDt/10)*std::log(1000.)/5;
    require(std::abs(release-.45860)<1e-5 && std::abs(.4678104397473947*trim/release-1)<1e-12,
            "Ring release is the 2DT divider on the PRA-aligned law, .459s T60");
    require(std::abs(ceres::ringDecaySeconds(ceres::ringReleaseVolts)/release-1)<1e-14,
            "Header DECAY TIME law at the fixed 2DT gives the derived release");
    for(unsigned n=1;n<=800;++n) {
        s.process();require(std::abs(s.modulationState().ringEnvelope-
            initial*std::exp(-std::log(1000.)*(n/fs)/release))<2e-13,"Ring fixed release toward0, independent of A/D");
    }
    // Full held attack followed by decay, with at most one internal comparator step.
    s.reset();s.noteOn(60);double maxValue=0;
    for(unsigned n=1;n<=2400;++n) {
        s.process();maxValue=std::max(maxValue,s.modulationState().ringEnvelope);
        if(n>fs*p.ringAttack+4) {
            const double expected=std::exp(-std::log(1000.)*(n/fs-p.ringAttack)/p.ringDecay);
            require(std::abs(s.modulationState().ringEnvelope-expected)<2*std::log(1000.)/(internal*p.ringDecay),
                "Held ring envelope decays toward0 with declared T60");
        }
    }
    require(maxValue>.999,"Ring attack must reach its normalized peak");
    // An unstored fifth key still counts on the trigger bus.
    ceres::Synth many(fs,5),one(fs,5);many.setPatch(p);one.setPatch(p);
    many.noteOn(60);one.noteOn(60);render(many,100);render(one,100);
    for(int note:{61,62,63,64})many.noteOn(note);
    require(many.modulationState().physicalKeyPresses==5,"Physical ledger counts an unstored fifth key");
    for(unsigned n=0;n<100;++n) {
        many.process();one.process();
        require(many.modulationState().ringEnvelope==one.modulationState().ringEnvelope,
                "Legato note-ons must not retrigger aggregate ring attack");
    }
    for(int note:{61,62,63,64})many.noteOff(note);
    require(many.modulationState().physicalKeyPresses==1,"Original key remains physically held");
    many.noteOn(65);many.process();one.process();
    require(many.modulationState().ringEnvelope==one.modulationState().ringEnvelope,
            "Another note while the original key remains down is still legato");
    many.sustain(true);many.noteOff(60);many.noteOff(65);
    require(many.modulationState().physicalKeyPresses==0,"Damper must not prevent physical all-keys-up rearm");
    render(many,50);const auto before=many.modulationState();many.noteOn(67);
    require(many.modulationState().ringEnvelope==before.ringEnvelope,"Retrigger preserves capacitor voltage immediately");
    many.process();require(many.modulationState().ringEnvelope>before.ringEnvelope,"Rearmed trigger starts attack despite damper");
    many.noteOn(67);many.noteOff(67);
    require(many.modulationState().physicalKeyPresses==1,"Repeated-key ledger uses matched press counts");
    many.allNotesOff();require(many.modulationState().physicalKeyPresses==0,"CC123 clears physical-key trigger ledger");
    many.noteOff(-1);many.noteOff(128);many.noteOn(128);
    require(many.modulationState().physicalKeyPresses==0,"Invalid notes cannot touch ring key ledger");
    p.ringRate=220;p.ringDepth=8;p.ringAttack=.001;many.setPatch(p);many.noteOn(60);
    render(many,16);require(many.modulationState().ringFrequency==220,"Total carrier respects220Hz ceiling including envelope");
    many.allSoundOff();require(many.modulationState().ringEnvelope==0 && many.modulationState().physicalKeyPresses==0,
        "Panic clears ring envelope/keys and wet output capacitor");
    require(rms(render(many,1000))==0,"Panic leaves exact silence with wet capacitor cleared");
}

double toneMagnitude(const std::vector<float>& samples,double frequency,double fs) {
    std::complex<double> sum=0;
    for(std::size_t i=0;i<samples.size();++i) {
        const double window=.5-.5*std::cos(2*pi*i/samples.size());
        sum+=double(samples[i])*window*std::polar(1.,-2*pi*frequency*i/fs);
    }
    return std::abs(sum);
}
void ringAudioAndFreeCarrier() {
    constexpr double fs=8000;
    auto p=sinePatch();p.ringMix=1;p.ringRate=47;p.ringDepth=0;p.volume=.01;
    ceres::Synth wet(fs,71),dry(fs,71),middle(fs,71);wet.setPatch(p);p.ringMix=0;dry.setPatch(p);
    p.ringMix=.5;middle.setPatch(p);
    // 15s of settling: the carrier's 100uF works into 33k (a 3.3s pole), and
    // its start-up charge would otherwise bias the offset feedthrough.
    wet.noteOn(69);dry.noteOn(69);middle.noteOn(69);render(wet,120000);render(dry,120000);render(middle,120000);
    const auto w=render(wet,8000),d=render(dry,8000),m=render(middle,8000);
    require(m!=w && m!=d,"Partial ring blend differs from both endpoints");
    // The B-10k MODULATION lever's own track loads the 8.04k at MI, so a
    // mid-lever blend is the average divided by 1+.25*10k/8.04k.
    const double sag=1+.25*10e3/(1/(1/(68e3/2+2.2e3)+1/(10e3+330)));
    for(std::size_t i=0;i<m.size();++i)
        require(std::abs(m[i]-.5*(w[i]+d[i])/sag)<1e-7,"Ring blend is the loaded lever's crossfade before the common rail");
    {   // Half-closed pedal: the cell (from the printed -16.5dB at travel .5)
        // takes MO off MI, so MI loads the lever less. MI's midband load by
        // nodal analysis, 1V at MI: the 68k-68k leg's midpoint with 2.2k to
        // ground (.33uF short), MO with the cell to MI and 10.33k to ground.
        const double g=1/68e3,gs=1/2.2e3,gl=1/(10e3+330);
        const auto nodes=[&](double cell) {
            const double a=2*g+gs,b=-g,c=-g,e=cell+g+gl,det=a*e-b*c;
            return std::make_pair((g*e-b*cell)/det,(a*cell-c*g)/det); // midpoint, MO
        };
        double low=1e-12,high=1;
        for(unsigned i=0;i<200;++i){const double cell=std::sqrt(low*high);
            (nodes(cell).second<std::pow(10,-16.5/20) ? low : high)=cell;}
        const auto [mid,mo]=nodes(low);
        const double closedLoad=1/(g*(1-mid)+low*(1-mo));
        require(closedLoad>3.5*8.04e3,"A half-closed pedal lifts MI's load several times");
        const double closedSag=1+.25*10e3/closedLoad;
        auto q=p;q.expression=.5;
        ceres::Synth cw(fs,71),cd(fs,71),cm(fs,71);
        q.ringMix=1;cw.setPatch(q);q.ringMix=0;cd.setPatch(q);q.ringMix=.5;cm.setPatch(q);
        cw.noteOn(69);cd.noteOn(69);cm.noteOn(69);render(cw,120000);render(cd,120000);render(cm,120000);
        const auto x=render(cw,8000),y=render(cd,8000),z=render(cm,8000);
        for(std::size_t i=0;i<z.size();++i)
            require(std::abs(z[i]-.5*(x[i]+y[i])/closedSag)<1e-7,"The lever's load follows the pedal's cell");
    }
    const double low=toneMagnitude(w,393,fs),high=toneMagnitude(w,487,fs);
    require(low>1 && high>1 && std::abs(low/high-1)<.02,"Balanced product produces both sum/difference sidebands");
    // Physical upper-pair steering has a typical-part DC offset and therefore
    // permits signal feedthrough/even sidebands. Independently derive the
    // carrier at pins 7-8 (100uF, then 33k in series to pin 7, which meets
    // pin 8 through 100 ohm || rpi; pin 8 on its bypassed bias network), then
    // integrate the matched-BJT current ratio rather than relaxing a limit.
    const double vt=1.380649e-23*298.15/1.602176634e-19;
    const double beta=((8-.75)/7300.)/12e-6;            // uA796 sheet, 12uA at Fig.1's I5
    const double ra=1/(1/1000.+2/125470.);
    const double rail=(15/390.+3*.75/10500.)/(1/390.+3/10500.+1/(2020.+ra));
    const double i5=(rail-.75)/10500.,rpi=beta*vt/(i5/2),shunt=100*rpi/(100+rpi);
    const std::complex<double> sc(0,2*(4*fs)*std::tan(pi*47/(4*fs)));
    const auto ya=1/1000.+sc*100e-6,ys=1/390.+sc*100e-6;
    const auto zb=1./(sc*100e-6+ya/(1.+820.*ya)+ys/(1.+1200.*ys));
    const auto hc=shunt/(1./(sc*100e-6)+33000.+shunt+zb);
    const double dc=-100*i5/beta;
    std::array<std::complex<double>,4> coefficients{};
    for(unsigned i=0;i<65536;++i) {
        const double phase=2*pi*i/65536.,volts=dc+1.6*std::abs(hc)*std::sin(phase);
        const double ratio=std::exp(volts/vt),steering=(ratio-1)/(ratio+1);
        for(unsigned h=0;h<4;++h)coefficients[h]+=steering*std::polar(1.,-static_cast<double>(h)*phase)/65536.;
    }
    require(std::abs(toneMagnitude(w,440,fs)/low-std::abs(coefficients[0]/coefficients[1]))<2e-4,
        "Nominal DC feedthrough matches physical BJT current-ratio oracle");
    for(unsigned h=2;h<=3;++h)
        require(std::abs(toneMagnitude(w,440-47*h,fs)/low-std::abs(coefficients[h]/coefficients[1]))<2e-4,
            "Even/odd carrier sidebands match physical BJT current-ratio oracle");
    // Absolute wet level. VR4 is trimmed peak-neutral (chosen by ear,
    // 2026-10-20; this fixture encoded the RMS-matched trim of 0.5.0, sqrt2
    // higher): for a steady midband carrier the two sidebands together peak
    // at the dry peak, so each sits at (1/2)*|c1|/(s_peak/2) of the dry tone,
    // with s_peak the steering of the midband 4.71mV carrier. The pin-1
    // coupling (10uF into 330+463 ohm) and the pin-6 coupling (10uF into
    // 2.53k+10k) act at 440 and 393Hz.
    {
        const double re=vt/i5,node=1/(1/470.+1/125000.+1/(beta*(470+2*re)));
        const double peak=std::tanh(1.6*shunt/(33000+shunt)/(2*vt));
        const auto hp=[&](double f,double tau){
            const std::complex<double> s(0,2*(4*fs)*std::tan(pi*f/(4*fs)));
            return std::abs(s*tau/(1.+s*tau));
        };
        const double couplings=hp(440,10e-6*(330+node))*hp(393,10e-6*(1/(1/2700.+1/40e3)+10e3));
        const double expected=std::abs(coefficients[1])/peak*couplings;
        const double measured=low/toneMagnitude(d,440,fs);
        if(std::abs(measured/expected-1)>2e-3)
            std::cerr<<"wet sideband/dry "<<measured<<" expected "<<expected<<'\n';
        require(std::abs(measured/expected-1)<2e-3,"Wet level follows the derived chain and peak-neutral VR4 trim");
        // Read the trimmer back off the engine's output. The modulator's
        // single-ended gain is divider(330 into the pin-1 node) times the
        // pin-6 load (2.7k||40k||10k) over the degeneration 470+2re; the wet
        // buffer adds 1+VR4/10k. Only their product reaches the output, so
        // this pins the derivation the verdict's figures rest on: the VR4
        // the engine implies must be a setting a B-100K trimmer can reach,
        // and the peak-neutral trim must be the quoted 38.0k / gain 4.80
        // (to their last printed digit). Same 2e-3 tolerance as above.
        const double modulator=node/(330+node)/(1/2700.+1/40e3+1/10e3)/(470+2*re);
        const double vr4=10e3*(measured/(std::abs(coefficients[1])*couplings*modulator)-1);
        const double vr4Peak=10e3*(1/(modulator*peak)-1);
        if(std::abs(vr4-vr4Peak)>2e-3*(10e3+vr4Peak))std::cerr<<"implied VR4 "<<vr4<<" expected "<<vr4Peak<<'\n';
        require(vr4>0 && vr4<100e3 && std::abs(vr4-vr4Peak)<2e-3*(10e3+vr4Peak),
            "Engine wet gain implies a reachable peak-neutral VR4");
        require(std::abs(vr4Peak-38.0e3)<50 && std::abs(1+vr4Peak/10e3-4.80)<.005,
            "Peak-neutral VR4 is the 38.0k / gain 4.80 the owner chose by ear");
    }
    require(toneMagnitude(d,440,fs)>low && toneMagnitude(d,393,fs)<.002*low,"Dry bypass retains fundamental without ring sidebands");
    // Carrier phase is independent of note gates, allocation and mix bypass.
    ceres::Synth a(fs,5),b(fs,5);p.ringRate=37;p.ringDepth=0;p.ringMix=0;a.setPatch(p);p.ringMix=1;b.setPatch(p);
    for(unsigned i=0;i<3000;++i) {
        if(i%137==0)a.noteOn(50+i%30);
        if(i%233==0)a.allNotesOff();
        if(i==1701)a.allSoundOff();
        a.process();b.process();
        require(a.modulationState().ringCarrier==b.modulationState().ringCarrier,
            "Ring carrier must free-run through notes, bypass and panic");
    }
    b.reset();b.noteOn(60);const auto first=render(b,1000);b.reset();b.noteOn(60);
    require(first==render(b,1000),"Reset restores ring phase/envelope/noise and deterministic audio");
}

void ringSignalPairLaw() {
    // Independent pin-1 scale. One bus unit is .5V at CP4 (M-board VI.1: the
    // sine at 1Vpp is the engine's +/-1); VI.4 gives .6Vpp at O for .8Vpp at
    // CP4 with the VCA EG at full SUSTAIN, .98 of its peak; one O drives I1
    // through 1k against the other three 1k branches and 47k; O1 follows I1;
    // 330 ohm then feeds the pin-1 node.
    const double vt=1.380649e-23*298.15/1.602176634e-19;
    const double beta=((8-.75)/7300.)/12e-6;
    const double ra=1/(1/1000.+2/125470.);
    const double rail=(15/390.+3*.75/10500.)/(1/390.+3/10500.+1/(2020.+ra));
    const double i5=(rail-.75)/10500.,re=vt/i5;
    const double node=1/(1/470.+1/125000.+1/(beta*(470+2*re)));
    const double others=1/(3/1e3+1/47e3);
    const double pinOne=.5*(.6/.8)/.98*others/(1e3+others)*node/(330+node);
    require(std::abs(pinOne-.05557)<1e-5,"Pin 1 sees 55.6mV per bus unit");
    // The pair's current split x by bisection (production runs Halley in
    // atanh(x)): V1-V4 = 2VT*atanh(x) + x*I5*470 (uA796 equivalent circuit,
    // each emitter on its own I5 sink, 470 ohm between them).
    const auto split=[&](double volts){
        double lo=-1,hi=1;
        for(int i=0;i<200;++i){
            const double mid=.5*(lo+hi);
            if(mid<=-1 || mid>=1)break;
            (2*vt*std::atanh(mid)+mid*i5*470>volts ? hi : lo)=mid;
        }
        return .5*(lo+hi);
    };
    const double full=i5*(470+2*re)/pinOne; // bus units a linear pair needs for x=1
    require(std::abs(full*pinOne-.5618)<1e-4,"Signal pair limits at I5*(470+2re), .56V on pin 1");
    const auto equivalent=[&](double signal){return split(pinOne*signal)*full;};
    // Sixteen virtual voices of sine and saw with full touch LEVEL drive pin
    // 1 well past the limit; a quiet single sine stays linear. Every sample
    // must follow the law at the derived scale.
    for(const bool loud:{true,false}) {
        auto p=sinePatch();p.ringMix=1;p.ringRate=47;p.ringDepth=0;
        if(loud){p.saw=1;p.filterLevel=1;p.ampLevel=1;p.pressureVolume=1;}
        else p.ampLevel=.05;
        ceres::Synth s(8000,23);
        require(s.configure(loud ? 16:1,4),"Virtual voice configuration");
        s.setPatch(p);if(loud)s.pressure(1);
        for(int note=0;note<(loud ? 16:1);++note)s.noteOn(40+2*note);
        double peakVolts=0,leastRatio=1,worstLinear=0;
        for(unsigned n=0;n<6000;++n) {
            require(std::isfinite(s.process()),"Finite ring audio");
            const auto m=s.modulationState();
            const double expected=equivalent(m.ringSignalInput);
            if(std::abs(m.ringSignalOutput-expected)>1e-12*std::max(1.,std::abs(m.ringSignalInput)))
                std::cerr<<"pair "<<m.ringSignalInput<<" -> "<<m.ringSignalOutput<<" expected "<<expected<<'\n';
            require(std::abs(m.ringSignalOutput-expected)<=1e-12*std::max(1.,std::abs(m.ringSignalInput)),
                "Production signal pair follows the degenerated-pair law at the aligned bus scale");
            require(std::abs(m.ringSignalOutput)<full,"Pair current never exceeds I5");
            peakVolts=std::max(peakVolts,std::abs(m.ringSignalInput)*pinOne);
            if(std::abs(m.ringSignalInput)>1e-9) {
                leastRatio=std::min(leastRatio,m.ringSignalOutput/m.ringSignalInput);
                worstLinear=std::max(worstLinear,std::abs(m.ringSignalOutput/m.ringSignalInput-1));
            }
        }
        if(loud) require(peakVolts>.8 && leastRatio<.75,"Loud render reaches the pair's limiting");
        else require(peakVolts<.005 && worstLinear<1e-5,"Quiet signals stay linear");
    }
}

void ringSignalPairChebyshevContract() {
    static_assert(ceres::Synth::outputLatency == 31, "outputLatency contract must remain 31");
    const double vt=1.380649e-23*298.15/1.602176634e-19;
    const double beta=((8-.75)/7300.)/12e-6;
    const double ra=1/(1/1000.+2/125470.);
    const double rail=(15/390.+3*.75/10500.)/(1/390.+3/10500.+1/(2020.+ra));
    const double i5=(rail-.75)/10500., re=vt/i5;
    const double node=1/(1/470.+1/125000.+1/(beta*(470+2*re)));
    const double others=1/(3/1e3+1/47e3);
    const double pinOne=.5*(.6/.8)/.98*others/(1e3+others)*node/(330+node);
    const double full=i5*(470+2*re)/pinOne;
    const auto exact=[&](double signal) {
        if(signal==0.0) return 0.0;
        const double volts=pinOne*signal;
        double lo=-1., hi=1.;
        for(int i=0;i<200;++i) {
            const double mid=.5*(lo+hi);
            if(mid<=-1 || mid>=1) break;
            (2*vt*std::atanh(mid)+mid*i5*470>volts ? hi : lo)=mid;
        }
        return .5*(lo+hi)*full;
    };

    require(ceres::ringSignalPairResponse(0.0)==0.0,"Zero maps to zero");
    double worstRel=0.0;
    for(int k=-600;k<=600;++k) {
        const double x=k*0.05; // [-30, 30] across linear, knee, and asymptote
        const double y=ceres::ringSignalPairResponse(x);
        const double ref=exact(x);
        require(std::isfinite(y),"ringSignalPairResponse must be finite across [-30, 30]");
        require(std::abs(y)<=full,"ringSignalPairResponse must remain bounded by I5*(470+2re)/pinOne");
        if(x!=0.0) {
            const double rel=std::abs(y-ref)/std::max(1e-30,std::abs(ref));
            worstRel=std::max(worstRel,rel);
            require(rel<1e-6,"ChebyshevPoly ringSignalPair must agree within -120 dB across [-30, 30]");
        }
    }
    for(double x:{1e-12,1e-9,1e-6,1e-3,10.999,11.0,11.001,50.0,360.0,1000.0}) {
        const double pos=ceres::ringSignalPairResponse(x);
        const double neg=ceres::ringSignalPairResponse(-x);
        const double ref=exact(x);
        require(std::isfinite(pos) && std::isfinite(neg),"Pointwise extreme finite");
        require(pos==-neg,"Odd symmetry preserved");
        require(std::abs(pos)<=full,"Bounded by full scale");
        const double rel=std::abs(pos-ref)/std::max(1e-30,std::abs(ref));
        worstRel=std::max(worstRel,rel);
        require(rel<1e-6,"ChebyshevPoly ringSignalPair must agree within -120 dB on wide sweep");
    }
    for(double bad:{std::numeric_limits<double>::quiet_NaN(),
                    std::numeric_limits<double>::infinity(),
                    -std::numeric_limits<double>::infinity()}) {
        const double y=ceres::ringSignalPairResponse(bad);
        require(std::isfinite(y) && y==0.0,"Nonfinite ringSignalPair input safely returns 0");
    }
    for(double huge:{1e20,-1e20,1e300,-1e300}) {
        const double y=ceres::ringSignalPairResponse(huge);
        require(std::isfinite(y) && std::abs(y)<=full+1e-12,"Huge finite ringSignalPair input remains bounded");
    }
}

void sustainKeyCvModes() {
    auto p=sinePatch();p.ampRelease=2;p.filterRelease=2;p.filterInitial=-1;p.filterPeak=2;
    p.hpCutoff=100;p.lpCutoff=1000;p.hpEnvelopeScale=.2;p.lpEnvelopeScale=.5;
    ceres::Synth s(8000,8);s.setPatch(p);s.noteOn(60);render(s,100);s.noteOff(60);
    const auto released=s.voiceState()[0];s.noteOn(72);
    require(s.voiceState()[0].keyNote==60,"Sustain I retains released-board key CV");
    p.sustainMode=2;s.setPatch(p);const auto opened=s.voiceState()[0];
    require(opened.note==60 && opened.keyNote==72,"Entering II immediately tracks last assigned key without changing ownership");
    require(opened.ampEnvelope==released.ampEnvelope && opened.filterEnvelope==released.filterEnvelope &&
        opened.oscillatorPhase==released.oscillatorPhase && !opened.held,"Opening SH must preserve all board charge/phase/gates");
    s.process();const auto sounding=s.voiceState()[0];const auto rows=s.modulationState();
    const double floor=1/(2*pi*1.5e-9*4.7e6);
    require(std::abs(sounding.oscillatorFrequency-523.2511306011972)<1e-10,"Released tail VCO tracks updated key CV");
    // Every board's EG also lifts the shared cutoff rows; their rise is
    // checked against the printed network in Ceres.sound_path_circuit_contracts.
    require(std::abs(sounding.hpFrequency-(floor+(p.hpCutoff-floor)*std::exp2(1+sounding.filterEnvelope*p.hpEnvelopeScale+rows.hpBus)))<1e-10,
        "Released tail HP shares updated keyboard voltage");
    require(std::abs(sounding.lpFrequency-(floor+(p.lpCutoff-floor)*std::exp2(1+sounding.filterEnvelope*p.lpEnvelopeScale+rows.lpBus)))<1e-9,
        "Released tail LP shares updated keyboard voltage");
    s.noteOn(67);require(s.voiceState()[0].keyNote==67 && s.voiceState()[1].keyNote==72,
        "New assignments retune free tails while held boards remain unchanged");
    p.sustainMode=1;s.setPatch(p);s.noteOn(76);
    require(s.voiceState()[0].keyNote==67,"Returning to I captures the current released key CV");
    s.allSoundOff();p.sustainMode=2;s.setPatch(p);s.sustain(true);s.noteOn(60);render(s,20);s.noteOff(60);
    const auto protectedBoard=s.voiceState()[0];s.noteOn(72);
    require(s.voiceState()[0].keyNote==60 && s.voiceState()[0].pedalHeld,"Software damper-held board stays protected in II");
    require(s.voiceState()[0].ampEnvelope==protectedBoard.ampEnvelope,"New key must not re-gate protected tail");
    s.sustain(false);require(s.voiceState()[0].keyNote==72 && !s.voiceState()[0].pedalHeld,
        "Pedal-up frees board and follows last assigned key in II");
    s.allSoundOff();require(s.activeVoices()==0 && rms(render(s,100))==0,"SustainII panic remains exact silence");
}

}

// processSilently() keeps an unheard engine warm: keys, pedal, EGs, glide
// and the ring carrier advance exactly as process() advances them, so the
// layer it feeds can fade back in mid-phrase.
void silentProcessing() {
    ceres::Patch p=ceres::preset("string1");p.glideMode=1;p.ringMix=.3;p.ringDepth=1;
    ceres::Synth heard(48000,9),silent(48000,9);heard.setPatch(p);silent.setPatch(p);
    const auto both=[&](auto&& event){event(heard);event(silent);};
    for(std::size_t n=0;n<96000;++n) {
        if(n==100)both([](ceres::Synth& s){s.noteOn(48,.7);s.noteOn(55,.5);});
        if(n==9000)both([](ceres::Synth& s){s.sustain(true);s.noteOff(48);s.pressure(.6);s.pitchBend(1.5);});
        if(n==30000)both([](ceres::Synth& s){s.noteOn(62,.9);s.sustain(false);});
        if(n==50000)both([](ceres::Synth& s){s.noteOff(55);s.noteOn(55,.3);});
        heard.process();
        if(n>=4000 && n<70000) silent.processSilently(); else silent.process();
        if(n%997==0 || n==69999) {
            const auto a=heard.allVoiceState(),b=silent.allVoiceState();
            for(std::size_t i=0;i<a.size();++i)
                require(a[i].note==b[i].note && a[i].keyNote==b[i].keyNote && a[i].held==b[i].held &&
                        a[i].pedalHeld==b[i].pedalHeld && a[i].ampEnvelope==b[i].ampEnvelope &&
                        a[i].filterEnvelope==b[i].filterEnvelope,
                        "Silent processing keeps every board's keys, pedal and EGs");
            const auto x=heard.modulationState(),y=silent.modulationState();
            require(x.sub==y.sub && x.hpBus==y.hpBus && x.lpBus==y.lpBus &&
                    x.ringEnvelope==y.ringEnvelope && x.ringCarrier==y.ringCarrier &&
                    x.ringCoupledCarrier==y.ringCoupledCarrier && x.physicalKeyPresses==y.physicalKeyPresses,
                    "Silent processing keeps SUB, shared cutoff buses, ring EG, carrier and key ledger");
            const auto sa=heard.soundPathState(),sb=silent.soundPathState();
            require(sa.hpResonance==sb.hpResonance && sa.lpResonance==sb.lpResonance &&
                    sa.commonVcaGain==sb.commonVcaGain,
                    "Silent processing keeps Q and common-VCA control buses live");
        }
    }
    double energy=0;
    for(std::size_t n=0;n<4800;++n){const double y=silent.process();require(std::isfinite(y),"Finite after silent processing");energy+=y*y;}
    require(energy>1e-4,"A silently processed engine sounds its held notes when heard again");
}
// Rest is a CPU measure: once every board is silent for a second the engine
// returns exact silence where its tail was already under 2^-24, and the
// clocks a later note reads keep time. A twin fed a negligible EXT sample
// never rests (canRest) and is otherwise the same engine.
void restingWhenSilent() {
    const double fs=48000;
    ceres::Patch p=ceres::preset("brass1");p.ringMix=.5;p.ringDepth=1;
    ceres::Synth resting(fs,5),awake(fs,5);resting.setPatch(p);awake.setPatch(p);
    for(int key:{48,55,60}){resting.noteOn(key,.8);awake.noteOn(key,.8);}
    std::size_t firstRest=0,restSamples=0;
    for(std::size_t n=0;n<8*48000;++n) {
        if(n==24000){resting.allNotesOff();awake.allNotesOff();}
        if(n==5*48000){resting.pressure(.7);awake.pressure(.7);}
        awake.externalInput(1e-300);
        const float a=awake.process(),r=resting.process();
        if(r==a)continue;
        require(r==0 && std::abs(a)<0x1p-24f,"A resting engine replaces only a tail under 2^-24 with silence");
        if(!restSamples)firstRest=n;
        ++restSamples;
    }
    require(restSamples>0 && firstRest<6*48000,"A silent engine rests within seconds of its release");
    for(int key:{50,57}){resting.noteOn(key,.6);awake.noteOn(key,.6);}
    double energy=0;
    for(std::size_t n=0;n<9600;++n){awake.externalInput(1e-300);awake.process();const double y=resting.process();energy+=y*y;}
    require(energy>1e-3,"A note wakes a resting engine");
    const auto r=resting.modulationState(),a=awake.modulationState();
    require(r.sub==a.sub && r.hpBus==a.hpBus && r.lpBus==a.lpBus &&
            r.ringCarrier==a.ringCarrier && r.ringCoupledCarrier==a.ringCoupledCarrier && r.ringFrequency==a.ringFrequency,
            "SUB, shared cutoff rows and the ring carrier keep time through a rest");
    // A live EXT signal keeps the engine awake, as it moves the SUB path.
    ceres::Synth fed(fs,5);fed.setPatch(p);fed.noteOn(60);
    std::size_t zeros=0;
    for(std::size_t n=0;n<8*48000;++n) {
        if(n==24000)fed.allNotesOff();
        fed.externalInput(.1*std::sin(.01*double(n)));
        zeros=fed.process()==0 ? zeros+1 : 0;
        require(zeros<4800,"An engine with a live EXT input does not rest");
    }
}
int main() {
    try {
        panelParameterRanges(); std::cout<<"PASS ring/SUB/Sustain mode ranges and validation\n";
        subOscillatorRoutes(); std::cout<<"PASS SUB shapes, sourced noise pole, destinations and separate PWM\n";
        ringEnvelopeAndKeyLedger(); std::cout<<"PASS ring RC timing, key ledger, legato/retrigger, bounds and panic\n";
        ringAudioAndFreeCarrier(); std::cout<<"PASS global ring sidebands, dry bypass, free carrier and reset\n";
        ringSignalPairLaw(); std::cout<<"PASS ring signal pair large-signal law at the aligned bus scale\n";
        ringSignalPairChebyshevContract(); std::cout<<"PASS ring signal pair ChebyshevPoly equivalence (<-120 dB) and finite/bounded contract\n";
        sustainKeyCvModes(); std::cout<<"PASS Sustain I/II live key CV, shared VCO/filters, state continuity and MIDI pedal adaptation\n";
        restingWhenSilent(); std::cout<<"PASS a silent engine rests, keeps its clocks and wakes for a note, not under a live EXT input\n";
        silentProcessing(); std::cout<<"PASS silent processing keeps keys, pedal, EGs and the ring carrier warm\n";
        parametersAndConstruction(); std::cout<<"PASS parameter ranges and constructor validation\n";
        circuitResponse(); std::cout<<"PASS physical source/Q capacitor transfer, four source loads, DC rejection, Q and slope\n";
        physicalCascade(); std::cout<<"PASS production cascade physical voltages, passive mixer, fixed Q current and VCA calibration\n";
        fixedConductanceModulation(); std::cout<<"PASS keyboard/envelope gm scaling with fixed feed conductance\n";
        masterPitchRouting(); std::cout<<"PASS shared master PITCH, independent oscillator routes, fixed feed floor and nominal range\n";
        deterministicAndReset(); std::cout<<"PASS deterministic seed and reset\n";
        outputCouplingResponse(); std::cout<<"PASS four output coupling RC transfers, decay and diagnostic validation\n";
        outputLifecycleAndPolarity(); std::cout<<"PASS output capacitor allocation/idle/panic lifecycle and dry-line polarity\n";
        allocationAndTails(); std::cout<<"PASS four voices, stealing, repeated notes and release tails\n";
        sustainAndPanic(); std::cout<<"PASS sustain, CC123 behavior and controller-preserving panic\n";
        globalReleaseEnvelope(); std::cout<<"PASS shared global release bounds, independent RC trajectories and held-note invariance\n";
        globalReleaseProduction(); std::cout<<"PASS global release production equivalence and live capacitor-state continuity\n";
        globalReleasePedalLifecycle(); std::cout<<"PASS global release versus MIDI pedal, panic and reset lifecycle\n";
        velocityAndRates(); std::cout<<"PASS hardware velocity behavior and sample-rate pitch invariance\n";
        waveformRelationships(); std::cout<<"PASS WSC saw/pulse polarity and folded-sine phase\n";
        envelopeAttackShape(); std::cout<<"PASS RC attack curvature, fixed duration, linear limit and retrigger charge\n";
        envelopeCurrentLimit(); std::cout<<"PASS optional saturating-current attack ODE, exact solution, limits and retrigger\n";
        factoryEnvelopeTiming(); std::cout<<"PASS factory five-RC envelope trajectories and engineering T60 compatibility\n";
        filterEnvelopeCoupling(); std::cout<<"PASS factory HP/LP envelope resistor ratios and engineering-patch compatibility\n";
        pwmSourceBehavior(); std::cout<<"PASS fixed PWM reset edge, duty, phase offset and sourced speed calibration\n";
        finiteAtExtremes(); std::cout<<"PASS extreme finite output and all factory presets\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr<<"FAIL "<<e.what()<<'\n'; return 1;
    }
}
