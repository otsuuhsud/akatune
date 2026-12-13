#include <juce_audio_processors/juce_audio_processors.h>
using namespace juce;

// ------------------------------------------------------------------ gammes
static int mask (std::initializer_list<int> l) { int m = 0; for (int i : l) m |= 1 << i; return m; }
static const int kScaleMask[] = { 0xFFF, mask ({0,2,4,5,7,9,11}), mask ({0,2,3,5,7,8,10}), mask ({0,2,3,5,7,8,11}),
                                  mask ({0,2,4,7,9}), mask ({0,3,5,7,10}), mask ({0,3,5,6,7,10}) };

static AudioProcessorValueTreeState::ParameterLayout makeLayout()
{
    using F = AudioParameterFloat; using R = NormalisableRange<float>;
    AudioProcessorValueTreeState::ParameterLayout l;
    l.add (std::make_unique<AudioParameterChoice> (ParameterID {"key",1}, "Key",
           StringArray {"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"}, 0));
    l.add (std::make_unique<AudioParameterChoice> (ParameterID {"scale",1}, "Scale",
           StringArray {"Chromatic","Major","Minor","Harmonic Minor","Pentatonic Major","Pentatonic Minor","Blues"}, 0));
    l.add (std::make_unique<AudioParameterChoice> (ParameterID {"type",1}, "Input Type",
           StringArray {"Soprano","Alto / Tenor","Low Male","Instrument"}, 1));
    l.add (std::make_unique<AudioParameterBool> (ParameterID {"bypass",1}, "Bypass", false));
    l.add (std::make_unique<F> (ParameterID {"retune",1},   "Retune Speed", R (0.f, 400.f, 1.f, 0.5f), 20.f));
    l.add (std::make_unique<F> (ParameterID {"humanize",1}, "Humanize",     R (0.f, 1.f, 0.01f), 0.f));
    l.add (std::make_unique<F> (ParameterID {"flex",1},     "Flex-Tune",    R (0.f, 1.f, 0.01f), 0.f));
    l.add (std::make_unique<F> (ParameterID {"natvib",1},   "Natural Vibrato", R (0.f, 1.f, 0.01f), 0.5f));
    l.add (std::make_unique<F> (ParameterID {"tracking",1}, "Tracking",     R (0.f, 1.f, 0.01f), 0.5f));
    l.add (std::make_unique<F> (ParameterID {"transpose",1},"Transpose",    R (-12.f, 12.f, 1.f), 0.f));
    l.add (std::make_unique<F> (ParameterID {"detune",1},   "Detune",       R (-100.f, 100.f, 1.f), 0.f));
    l.add (std::make_unique<F> (ParameterID {"mix",1},      "Mix",          R (0.f, 1.f, 0.01f), 1.f));
    l.add (std::make_unique<F> (ParameterID {"out",1},      "Output",       R (-24.f, 12.f, 0.1f), 0.f));
    return l;
}

//==================================================================== DSP
// Detection: YIN (de Cheveigne & Kawahara, 2002) sur signal mono decime.
// Correction: decalage de hauteur par deux lectures croisees d'une ligne a retard, fenetre = multiple pair de la periode
// (type PSOLA simplifie), ce qui garde grossierement le timbre.
class AkaTune : public AudioProcessor
{
public:
    AkaTune() : AudioProcessor (BusesProperties().withInput ("In", AudioChannelSet::stereo())
                                                 .withOutput ("Out", AudioChannelSet::stereo())) {}

    void prepareToPlay (double sr, int) override
    {
        sampleRate = sr;
        decim = jmax (1, (int) std::round (sr / 22050.0));
        for (auto& b : buf) b.assign (kBuf, 0.f);
        ana.assign (kAna, 0.f); tmp.assign (kAna, 0.f); dn.assign (kAna, 0.f);
        wpos = anaPos = 0; hopCount = decCnt = 0; decAcc = 0.f;
        base = 0.002f * (float) sr;
        D0 = base + 0.5f * 0.02f * (float) sr;              // latence fixe, aussi appliquee au signal dry
        W = Wt = 0.02f * (float) sr; phi = 0.f;
        setLatencySamples (roundToInt (D0));
        ratioSm.reset (sr, 0.015);  ratioSm.setCurrentAndTargetValue (1.f);
        voicedSm.reset (sr, 0.03);  voicedSm.setCurrentAndTargetValue (0.f);
        slow = shiftSm = 0.f; havePitch = false; missHops = 0; heldHops = 0; lastNote = -1000;
        prevOut = prevMix = -1.f;
    }
    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    { return l.getMainInputChannelSet() == AudioChannelSet::stereo() && l.getMainOutputChannelSet() == AudioChannelSet::stereo(); }

    void processBlock (AudioBuffer<float>& b, MidiBuffer&) override
    {
        ScopedNoDenormals nd;
        auto P = [this] (const char* id) { return apvts.getRawParameterValue (id)->load(); };
        pRetune = P ("retune"); pHum = P ("humanize"); pFlex = P ("flex"); pNat = P ("natvib"); pTrack = P ("tracking");
        pTrans = P ("transpose"); pDetune = P ("detune");
        pKey = (int) P ("key"); pScale = (int) P ("scale"); pType = (int) P ("type");
        const float mix = P ("bypass") > 0.5f ? 0.f : P ("mix"), out = Decibels::decibelsToGain (P ("out"));
        if (prevOut < 0) { prevOut = out; prevMix = mix; }
        const int n = b.getNumSamples();
        float* ch[2] = { b.getWritePointer (0), b.getWritePointer (1) };

        for (int i = 0; i < n; ++i)
        {
            const float l = ch[0][i], r = ch[1][i];
            buf[0][(size_t) (wpos & kMask)] = l; buf[1][(size_t) (wpos & kMask)] = r;
            decAcc += 0.5f * (l + r);
            if (++decCnt >= decim) { ana[(size_t) (anaPos & (kAna - 1))] = decAcc / (float) decim; ++anaPos; decAcc = 0.f; decCnt = 0; }
            if (++hopCount >= kHop) { hopCount = 0; analyze(); }

            const float ratio = ratioSm.getNextValue(), vs = voicedSm.getNextValue();
            W += (Wt - W) * 0.0005f;
            phi -= (ratio - 1.f) / W; phi -= std::floor (phi);
            float p1 = phi + 0.5f; if (p1 >= 1.f) p1 -= 1.f;
            float w0 = std::sin (MathConstants<float>::pi * phi); w0 *= w0;    // fenetres sin^2 decalees d'une demi-fenetre: somme = 1
            const float d0 = phi * W + base, d1 = p1 * W + base;
            const float m = (prevMix + (mix - prevMix) * (float) i / (float) n) * vs;
            for (int c = 0; c < 2; ++c)
            {
                const float clean = rd (c, D0), sh = w0 * rd (c, d0) + (1.f - w0) * rd (c, d1);
                ch[c][i] = clean + m * (sh - clean);
            }
            ++wpos;
        }
        b.applyGainRamp (0, n, prevOut, out);
        prevOut = out; prevMix = mix;
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Aka Tune"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}
    void getStateInformation (MemoryBlock& m) override { if (auto x = apvts.copyState().createXml()) copyXmlToBinary (*x, m); }
    void setStateInformation (const void* d, int s) override
    { if (auto x = getXmlFromBinary (d, s)) if (x->hasTagName (apvts.state.getType())) apvts.replaceState (ValueTree::fromXml (*x)); }

    AudioProcessorValueTreeState apvts { *this, nullptr, "state", makeLayout() };

private:
    static constexpr int kBuf = 16384, kMask = kBuf - 1, kAna = 2048, kWin = 1024, kHop = 512;

    float rd (int c, float d) const      // lecture interpolee lineairement, d = retard en echantillons
    {
        const int di = (int) d; const float fr = d - (float) di;
        return buf[(size_t) c][(size_t) ((wpos - di) & kMask)] * (1.f - fr) + buf[(size_t) c][(size_t) ((wpos - di - 1) & kMask)] * fr;
    }

    int nearestNote (float m) const
    {
        const int r = roundToInt (m), msk = kScaleMask[pScale]; int best = r; float bd = 1e9f;
        for (int k = -6; k <= 6; ++k)
        {
            const int nn = r + k, pc = (((nn - pKey) % 12) + 12) % 12;
            if ((msk >> pc) & 1) { const float d = std::abs ((float) nn - m); if (d < bd) { bd = d; best = nn; } }
        }
        return best;
    }

    float yin (int tMin, int tMax, float thr)     // renvoie la periode (en echantillons decimes) ou 0
    {
        float run = 0.f; dn[0] = 1.f;
        for (int t = 1; t <= tMax; ++t)
        {
            float s = 0.f;
            for (int j = 0; j < kWin; ++j) { const float df = tmp[(size_t) j] - tmp[(size_t) (j + t)]; s += df * df; }
            run += s; dn[(size_t) t] = run > 0.f ? s * (float) t / run : 1.f;
        }
        for (int t = tMin; t <= tMax; ++t)
            if (dn[(size_t) t] < thr)
            {
                while (t + 1 <= tMax && dn[(size_t) t + 1] < dn[(size_t) t]) ++t;
                if (t > 1 && t < tMax)       // interpolation parabolique
                {
                    const float a = dn[(size_t) t - 1], bb = dn[(size_t) t], c = dn[(size_t) t + 1], den = a - 2.f * bb + c;
                    if (std::abs (den) > 1e-9f) return (float) t + 0.5f * (a - c) / den;
                }
                return (float) t;
            }
        return 0.f;
    }

    // shortcut: calcule dans le thread audio toutes les 512 echantillons (~30 Mmult/s), a deplacer sur un thread si CPU
    void analyze()
    {
        static const float fmin[] = { 150, 80, 50, 60 }, fmax[] = { 1000, 700, 400, 1500 };
        const float fsd = (float) (sampleRate / decim), dt = (float) kHop / (float) sampleRate;
        const int tMin = jmax (2, (int) (fsd / fmax[pType])), tMax = jmin ((int) (fsd / fmin[pType]), kAna - kWin - 2), n = kWin + tMax;
        for (int j = 0; j < n; ++j) tmp[(size_t) j] = ana[(size_t) ((anaPos - n + j) & (kAna - 1))];
        float e = 0.f; for (int j = tMax; j < n; ++j) e += tmp[(size_t) j] * tmp[(size_t) j];
        const float tau = std::sqrt (e / (float) kWin) > 0.005f ? yin (tMin, tMax, jmap (pTrack, 0.30f, 0.08f)) : 0.f;

        if (tau <= 0.f) { if (++missHops >= 3) { havePitch = false; voicedSm.setTargetValue (0.f); } return; }
        missHops = 0;
        const float f0 = fsd / tau, inMidi = 69.f + 12.f * std::log2 (f0 / 440.f);
        if (!havePitch || std::abs (inMidi - slow) > 1.f) { slow = inMidi; heldHops = 0; shiftSm = pTrans + pDetune / 100.f; }
        else slow += (inMidi - slow) * (1.f - std::exp (-dt / 0.15f));   // hauteur moyenne lente: decide la note, sans le vibrato
        const int note = nearestNote (slow);
        if (note != lastNote) { lastNote = note; heldHops = 0; } else ++heldHops;

        float o = (float) note - slow;                                  // ecart a corriger (en demi-tons)
        const float z = pFlex * 0.5f; o -= jlimit (-z, z, o);           // Flex-Tune: zone morte jusqu'a 50 cents
        const float desired = o - (1.f - pNat) * (inMidi - slow) + pTrans + pDetune / 100.f;   // Natural Vibrato: garde une part du vibrato
        const float tauR = pRetune / 1000.f * (1.f + pHum * 3.f * jmin (1.f, (float) heldHops * dt));   // Humanize: plus lent sur note tenue
        shiftSm += (tauR < 1e-4f ? 1.f : 1.f - std::exp (-dt / tauR)) * (desired - shiftSm);
        havePitch = true;

        const int k = 2 * jmax (1, (int) std::ceil (0.0075f * f0));      // fenetre = k periodes, k pair
        Wt = jlimit (0.012f * (float) sampleRate, 0.04f * (float) sampleRate, (float) k * (float) sampleRate / f0);
        voicedSm.setTargetValue (1.f);
        ratioSm.setTargetValue (std::pow (2.f, jlimit (-24.f, 24.f, shiftSm) / 12.f));
    }

    std::array<std::vector<float>, 2> buf;
    std::vector<float> ana, tmp, dn;
    SmoothedValue<float> ratioSm, voicedSm;
    int64 wpos = 0, anaPos = 0;
    double sampleRate = 44100;
    int decim = 2, hopCount = 0, decCnt = 0, missHops = 0, heldHops = 0, lastNote = -1000;
    int pKey = 0, pScale = 0, pType = 1;
    float pRetune = 0, pHum = 0, pFlex = 0, pNat = 0, pTrack = 0, pTrans = 0, pDetune = 0;
    float decAcc = 0, base = 0, D0 = 0, W = 1, Wt = 1, phi = 0, slow = 0, shiftSm = 0, prevOut = -1, prevMix = -1;
    bool havePitch = false;
};

//==================================================================== GUI
static const Colour kInk (0xff1a1410), kCream (0xfffff1cf), kPink (0xffff5fa2), kMint (0xff7fe0b0), kYellow (0xffffd23f);

struct TuneLook : LookAndFeel_V4
{
    void drawRotarySlider (Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider&) override
    {
        auto r = Rectangle<float> ((float) x, (float) y, (float) w, (float) h).reduced (4.f);
        const float rad = jmin (r.getWidth(), r.getHeight()) / 2.f, ang = a0 + pos * (a1 - a0);
        const auto c = r.getCentre();
        Path track; track.addCentredArc (c.x, c.y, rad, rad, 0.f, a0, a1, true);
        g.setColour (kCream.withAlpha (0.55f)); g.strokePath (track, PathStrokeType (5.f, PathStrokeType::curved, PathStrokeType::rounded));
        Path val; val.addCentredArc (c.x, c.y, rad, rad, 0.f, a0, ang, true);
        g.setColour (kCream); g.strokePath (val, PathStrokeType (5.f, PathStrokeType::curved, PathStrokeType::rounded));
        const float kr = rad - 9.f;
        g.setColour (Colours::black.withAlpha (0.35f)); g.fillEllipse (c.x - kr + 2, c.y - kr + 4, 2 * kr, 2 * kr);
        g.setGradientFill (ColourGradient (Colour (0xff4a4a4a), c.x - kr, c.y - kr, Colour (0xff0c0c0c), c.x + kr, c.y + kr, false));
        g.fillEllipse (c.x - kr, c.y - kr, 2 * kr, 2 * kr);
        g.setColour (Colours::white.withAlpha (0.18f)); g.fillEllipse (c.x - kr * 0.7f, c.y - kr * 0.8f, kr * 0.9f, kr * 0.5f);
        Path lever; lever.startNewSubPath (-10.f, 8.f); lever.lineTo (10.f, 8.f); lever.lineTo (5.f, -(kr + 9.f)); lever.lineTo (-5.f, -(kr + 9.f)); lever.closeSubPath();
        auto t = AffineTransform::rotation (ang).translated (c);
        g.setColour (Colour (0xff0a0a0a)); g.fillPath (lever.createPathWithRoundedCorners (4.f), t);
        Path hl; hl.startNewSubPath (-1.5f, 3.f); hl.lineTo (-1.f, -(kr + 4.f));
        g.setColour (Colours::white.withAlpha (0.85f)); g.strokePath (hl, PathStrokeType (1.6f, PathStrokeType::curved, PathStrokeType::rounded), t);
    }

    void drawComboBox (Graphics& g, int w, int h, bool, int, int, int, int, ComboBox&) override
    {
        auto r = Rectangle<float> (0.f, 0.f, (float) w, (float) h).reduced (1.5f);
        g.setColour (kCream); g.fillRoundedRectangle (r, 7.f);
        g.setColour (kInk);   g.drawRoundedRectangle (r, 7.f, 2.5f);
        Path t; t.addTriangle (r.getRight() - 22.f, r.getCentreY() - 4.f, r.getRight() - 8.f, r.getCentreY() - 4.f, r.getRight() - 15.f, r.getCentreY() + 5.f);
        g.fillPath (t);
    }
    Font getComboBoxFont (ComboBox&) override { return Font (FontOptions (15.f, Font::bold)); }

    void drawToggleButton (Graphics& g, ToggleButton& b, bool, bool) override
    {
        auto led = Rectangle<float> (22.f, 22.f).withCentre ({ 16.f, (float) b.getHeight() * 0.5f });
        g.setGradientFill (ColourGradient (Colour (0xffeeeeee), led.getX(), led.getY(), Colour (0xff808080), led.getRight(), led.getBottom(), false));
        g.fillEllipse (led); g.setColour (kInk); g.drawEllipse (led, 2.f);
        if (b.getToggleState()) { g.setColour (kPink); g.fillEllipse (led.reduced (6.f)); g.setColour (kInk); g.drawEllipse (led.reduced (6.f), 1.5f); }
        g.setColour (kInk); g.setFont (Font (FontOptions (15.f, Font::bold)));
        g.drawText (b.getButtonText(), 34, 0, b.getWidth() - 34, b.getHeight(), Justification::centredLeft);
    }
};

class LitEditor : public AudioProcessorEditor
{
public:
    LitEditor (AkaTune& p) : AudioProcessorEditor (p), st (p.apvts)
    {
        setLookAndFeel (&look);
        makeTexture();
        const char* ids[]   = { "retune","natvib","flex", "humanize","tracking","detune", "transpose","mix","out" };
        const char* names[] = { "RETUNE ms","NAT. VIBRATO","FLEX-TUNE", "HUMANIZE","TRACKING","DETUNE ct", "TRANSPOSE","MIX","OUTPUT dB" };
        for (int i = 0; i < 9; ++i) knobs.add (new Knob (st, ids[i], names[i], *this));
        combos.add (new Choice (st, "key", *this, 268, 90));
        combos.add (new Choice (st, "scale", *this, 368, 190));
        combos.add (new Choice (st, "type", *this, 568, 190));
        bypass.setButtonText ("BYPASS"); bypass.setBounds (650, 408, 140, 30); addAndMakeVisible (bypass);
        bypassA = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (st, "bypass", bypass);
        setSize (830, 450);   // en dernier: declenche resized()
    }
    ~LitEditor() override { setLookAndFeel (nullptr); }

    void paint (Graphics& g) override
    {
        g.drawImageAt (bg, 0, 0);
        drawMascot (g);
        g.setColour (kInk.withAlpha (0.8f)); g.setFont (Font (FontOptions (11.f, Font::bold)));
        g.drawText ("KEY", 268, 6, 90, 14, Justification::centred);
        g.drawText ("SCALE", 368, 6, 190, 14, Justification::centred);
        g.drawText ("INPUT TYPE", 568, 6, 190, 14, Justification::centred);
        g.setFont (Font (FontOptions (12.f, Font::italic)));          // notes "a la main"
        for (auto [i, txt] : { std::pair<int, const char*> {0, "0 = robot!"}, {1, "keeps the wobble"}, {2, "lazy zone"} })
            g.drawFittedText (txt, 268 + i * 180 + 118, 80, 62, 40, Justification::topLeft, 3);
        g.setColour (kCream.withAlpha (0.92f)); g.setFont (Font (FontOptions (40.f, Font::bold)));
        g.drawText ("AKA TUNE", 22, 396, 300, 46, Justification::centredLeft);
        g.setColour (kInk.withAlpha (0.7f)); g.setFont (Font (FontOptions (10.f, Font::bold)));
        g.drawText ("PITCH CORRECTION  /  BUILT WITH JUCE", 24, 436, 300, 12, Justification::centredLeft);
    }

    void resized() override
    {
        for (int i = 0; i < knobs.size(); ++i)
        {
            const int x = 268 + (i % 3) * 180, y = 56 + (i / 3) * 112;
            knobs[i]->s.setBounds (x + 10, y, 100, 94);
            knobs[i]->l.setBounds (x + 10, y + 94, 100, 16);
        }
    }

private:
    void makeTexture()   // fond "carton": bruit + taches
    {
        bg = Image (Image::RGB, 830, 450, false);
        Random rng (42);
        for (int y = 0; y < 450; ++y)
            for (int x = 0; x < 830; ++x)
            {
                const float v = rng.nextFloat() * 22.f - 11.f, dx = (x - 415.f) / 415.f, dy = (y - 225.f) / 225.f, vig = 1.f - 0.18f * (dx * dx + dy * dy);
                bg.setPixelAt (x, y, Colour::fromFloatRGBA (jlimit (0.f, 1.f, (0.78f + v / 255.f) * vig), jlimit (0.f, 1.f, (0.63f + v / 255.f) * vig),
                                                            jlimit (0.f, 1.f, (0.42f + v / 255.f) * vig), 1.f));
            }
        Graphics g (bg);
        for (int i = 0; i < 40; ++i)
        { g.setColour (Colour (0xff6b4a20).withAlpha (0.03f + 0.04f * rng.nextFloat()));
          g.fillEllipse (rng.nextFloat() * 830.f, rng.nextFloat() * 450.f, 20.f + rng.nextFloat() * 70.f, 10.f + rng.nextFloat() * 40.f); }
    }

    static void note (Graphics& g, float x, float y, float s, Colour c)
    {
        g.setColour (kInk); g.fillEllipse (x - 1, y - 1, 16 * s, 12 * s);
        g.setColour (c);    g.fillEllipse (x + 2, y + 2, 10 * s, 7 * s);
        Path p; p.startNewSubPath (x + 14 * s, y + 4 * s); p.lineTo (x + 14 * s, y - 28 * s); p.quadraticTo (x + 28 * s, y - 20 * s, x + 21 * s, y - 8 * s);
        g.setColour (kInk); g.strokePath (p, PathStrokeType (3.f, PathStrokeType::curved, PathStrokeType::rounded));
    }

    void drawMascot (Graphics& g)   // micro cartoon original, dessine en vectoriel
    {
        const float cx = 135.f;
        Path handle; handle.startNewSubPath (cx - 30, 255); handle.lineTo (cx + 30, 255); handle.lineTo (cx + 18, 355); handle.lineTo (cx - 18, 355); handle.closeSubPath();
        handle = handle.createPathWithRoundedCorners (10.f);
        g.setColour (kPink); g.fillPath (handle); g.setColour (kInk); g.strokePath (handle, PathStrokeType (3.5f));
        g.setColour (kYellow); g.fillRoundedRectangle (cx - 44, 238, 88, 26, 8.f); g.setColour (kInk); g.drawRoundedRectangle (cx - 44, 238, 88, 26, 8.f, 3.5f);
        Path head; head.addEllipse (cx - 80, 90, 160, 160);
        g.setColour (kMint); g.fillPath (head);
        g.saveState(); g.reduceClipRegion (head);                       // grille hachuree
        g.setColour (kInk.withAlpha (0.18f));
        for (int i = -200; i < 200; i += 14) { g.drawLine (cx + i, 90, cx + i + 160, 250, 1.5f); g.drawLine (cx + i + 160, 90, cx + i, 250, 1.5f); }
        g.restoreState();
        g.setColour (kInk); g.strokePath (head, PathStrokeType (3.5f));
        for (float ex : { cx - 44.f, cx + 8.f })                        // yeux
        { g.setColour (Colours::white); g.fillEllipse (ex, 132, 34, 42); g.setColour (kInk); g.drawEllipse (ex, 132, 34, 42, 3.f); g.fillEllipse (ex + 11, 148, 13, 17); }
        g.setColour (kInk); g.fillEllipse (cx - 26, 188, 52, 40);       // bouche ouverte qui chante
        g.saveState(); Path m; m.addEllipse (cx - 26, 188, 52, 40); g.reduceClipRegion (m);
        g.setColour (kPink); g.fillEllipse (cx - 16, 210, 32, 22); g.restoreState();
        note (g, 28, 140, 1.1f, kYellow); note (g, 206, 100, 1.0f, kPink);
        Path star; star.addStar ({ 220.f, 190.f }, 4, 4.f, 14.f); g.setColour (kYellow); g.fillPath (star); g.setColour (kInk); g.strokePath (star, PathStrokeType (2.f));
        Path stairs; stairs.startNewSubPath (22, 372);                  // escalier de notes = pitch corrige
        for (int i = 0; i < 6; ++i) { stairs.lineTo (22 + 38.f * (float) i + 38.f, 372 - 10.f * (float) (i % 3)); stairs.lineTo (22 + 38.f * (float) i + 38.f, 372 - 10.f * (float) ((i + 1) % 3)); }
        g.setColour (kInk); g.strokePath (stairs, PathStrokeType (3.f, PathStrokeType::curved, PathStrokeType::rounded));
    }

    struct Knob
    {
        Slider s { Slider::RotaryVerticalDrag, Slider::TextBoxBelow };
        Label l;
        AudioProcessorValueTreeState::SliderAttachment a;
        Knob (AudioProcessorValueTreeState& st, const char* id, const char* name, Component& parent) : a (st, id, s)
        {
            l.setText (name, dontSendNotification); l.setJustificationType (Justification::centred);
            l.setColour (Label::textColourId, kInk); l.setFont (Font (FontOptions (12.f, Font::bold)));
            s.setTextBoxStyle (Slider::TextBoxBelow, false, 70, 16);
            s.setColour (Slider::textBoxTextColourId, kInk);
            s.setColour (Slider::textBoxBackgroundColourId, Colours::transparentBlack);
            s.setColour (Slider::textBoxOutlineColourId, Colours::transparentBlack);
            s.setRotaryParameters (MathConstants<float>::pi * 1.2f, MathConstants<float>::pi * 2.8f, true);
            auto* prm = st.getParameter (id);
            s.setDoubleClickReturnValue (true, prm->convertFrom0to1 (prm->getDefaultValue()));
            parent.addAndMakeVisible (s); parent.addAndMakeVisible (l);
        }
    };
    struct Choice
    {
        ComboBox c;
        std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> a;
        Choice (AudioProcessorValueTreeState& st, const char* id, Component& parent, int x, int w)
        {
            c.setColour (ComboBox::textColourId, kInk);
            c.addItemList (dynamic_cast<AudioParameterChoice*> (st.getParameter (id))->choices, 1);
            a = std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment> (st, id, c);
            c.setBounds (x, 22, w, 28); parent.addAndMakeVisible (c);
        }
    };

    TuneLook look;
    AudioProcessorValueTreeState& st;
    Image bg;
    OwnedArray<Knob> knobs;
    OwnedArray<Choice> combos;
    ToggleButton bypass;
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> bypassA;
};

AudioProcessorEditor* AkaTune::createEditor() { return new LitEditor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new AkaTune(); }
