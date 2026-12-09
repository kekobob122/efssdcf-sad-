#include <juce_audio_utils/juce_audio_utils.h>
#include "Tuner.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_GIF
#include <stb_image.h>
using namespace juce;

static const char* noteIds[]   = { "n0","n1","n2","n3","n4","n5","n6","n7","n8","n9","n10","n11" };
static const char* noteNames[] = { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };
static const char* ids[]   = { "speed","amount","drive","lowcut","highcut","echo","reverb","gain","bass","mid","treble","time","comp","double","ref","vib","vibrate","chorus" };
static const char* names[] = { "Retune ms","Tune %","Drive %","Low Cut Hz","High Cut Hz","Echo %","Reverb %","Gain dB","Bass dB","Mid dB","Treble dB","Delay ms","Compressor %","Doubler %","Referenz Hz","Vibrato ct","Vib-Tempo Hz","Chorus %" };
static const float lo[] = { 0, 0, 0, 20, 2000, 0, 0, -24, -12, -12, -12, 50, 0, 0, 415, 0, 0, 0 };
static const float hi[] = { 200, 100, 100, 500, 20000, 100, 100, 12, 12, 12, 12, 600, 100, 100, 466, 100, 10, 100 };

struct Preset { const char* name; float v[18]; };
static const Preset presets[] = {
    { "Clean Tune",       { 12, 100,  0,  80, 20000, 12, 18,  0, 0, -1, 3, 250, 35, 0, 440, 0, 5, 0 } },
    { "Yeat Style",       {  0, 100, 45, 140, 14000, 15, 25, -3, 2, -2, 3, 300, 65, 40, 440, 0, 5, 20 } },
    { "Ken Carson Style", {  0, 100, 70, 180, 12000, 10, 15, -5, 4, -3, 2, 220, 70, 45, 440, 0, 5, 15 } },
    { "Juice WRLD Style", { 6, 100, 10, 100, 17000, 22, 28,  0, 1, 0, 2, 340, 55, 25, 440, 6, 5, 30 } },
    { "Lil Peep Style",   { 15, 100, 30, 150,  7000, 18, 55, -2, 2, 1, -3, 380, 45, 50, 440, 10, 5.5f, 45 } },
};
static constexpr int numPresets = (int) std::size(presets);

class RapTune : public AudioProcessor {
public:
    RapTune() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo())
                                                .withOutput("Out", AudioChannelSet::stereo())),
                state(*this, nullptr, "S", layout()) {}

    static AudioProcessorValueTreeState::ParameterLayout layout() {
        AudioProcessorValueTreeState::ParameterLayout l;
        l.add(std::make_unique<AudioParameterChoice>(ParameterID{"key",1}, "Key",
              StringArray{"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"}, 0));
        l.add(std::make_unique<AudioParameterChoice>(ParameterID{"scale",1}, "Scale",
              StringArray{"Chromatisch","Major","Minor"}, 2));
        for (int i = 0; i < 18; ++i)
            l.add(std::make_unique<AudioParameterFloat>(ParameterID{ids[i],1}, names[i],
                  NormalisableRange<float>(lo[i], hi[i], 0.1f), presets[0].v[i]));
        for (int i = 0; i < 12; ++i)
            l.add(std::make_unique<AudioParameterBool>(ParameterID{noteIds[i],1}, String("Note ") + noteNames[i], true));
        l.add(std::make_unique<AudioParameterBool>(ParameterID{"bypass",1}, "Bypass", false));
        return l;
    }

    void prepareToPlay(double s, int) override {
        sr = s; tuner.prepare(s); setLatencySamples(tuner.latency());
        hp.reset(); lp.reset(); reverb.setSampleRate(s); reverb.reset();
        echo.assign((size_t) s, 0.f); e = 0; low.reset(); mid.reset(); high.reset();
        dbl.fill(0.f); cbuf.fill(0.f); w = 0; cw = 0; env = 0.f;
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout& b) const override {
        auto out = b.getMainOutputChannelSet();
        return b.getMainInputChannelSet() == out
            && (out == AudioChannelSet::mono() || out == AudioChannelSet::stereo());
    }

    void processBlock(AudioBuffer<float>& b, MidiBuffer&) override {
        ScopedNoDenormals nd;
        if (state.getRawParameterValue("bypass")->load() > 0.5f) { meterNote = 0.f; return; }
        const int n = b.getNumSamples(), ch = b.getNumChannels();
        auto p = [this](const char* id) { return state.getRawParameterValue(id)->load(); };
        int key = (int)p("key"), scale = (int)p("scale");
        float speed = p("speed"), amount = p("amount") * 0.01f, drive = p("drive") * 0.01f;
        float ec = p("echo") * 0.01f, rv = p("reverb") * 0.01f;
        float gain = Decibels::decibelsToGain(p("gain"));
        hp.setCoefficients(IIRCoefficients::makeHighPass(sr, p("lowcut")));
        lp.setCoefficients(IIRCoefficients::makeLowPass(sr, jmin((double)p("highcut"), sr * 0.45)));

        auto g2 = [&p](const char* id) { return Decibels::decibelsToGain(p(id)); };
        low.setCoefficients(IIRCoefficients::makeLowShelf(sr, 200.0, 0.707, g2("bass")));
        mid.setCoefficients(IIRCoefficients::makePeakFilter(sr, 1500.0, 0.8, g2("mid")));
        high.setCoefficients(IIRCoefficients::makeHighShelf(sr, 6000.0, 0.707, g2("treble")));
        const size_t len = echo.size();
        const size_t lag = jlimit((size_t) 1, len - 1, (size_t) (p("time") * 0.001 * sr));

        const float cp = p("comp") * 0.01f, db = p("double") * 0.006f;
        const float att = 1.f - (float) std::exp(-1.0 / (0.005 * sr));
        const float rel = 1.f - (float) std::exp(-1.0 / (0.08 * sr));
        const size_t d1 = (size_t) (0.017 * sr), d2 = (size_t) (0.029 * sr);

        int noteMask = 0;
        for (int j = 0; j < 12; ++j)
            if (state.getRawParameterValue(noteIds[j])->load() > 0.5f) noteMask |= 1 << j;
        const float chorusMix = p("chorus") * 0.01f;
        const float refHz = p("ref"), vibCents = p("vib"), vibRate = p("vibrate");

        float* l = b.getWritePointer(0);
        float* r = ch > 1 ? b.getWritePointer(1) : nullptr;
        for (int i = 0; i < n; ++i) {
            float x = r ? 0.5f * (l[i] + r[i]) : l[i];
            x = tuner.process(x, key, scale, speed, amount, noteMask, refHz, vibCents, vibRate);
            x = lp.processSingleSampleRaw(hp.processSingleSampleRaw(x));
            float g = 1.f + drive * 12.f;
            x = x * (1.f - drive) + drive * std::tanh(x * g) / std::sqrt(g) * 1.5f;
            x = high.processSingleSampleRaw(mid.processSingleSampleRaw(low.processSingleSampleRaw(x)));
            // Kompressor
            float level = std::abs(x);
            env += (level - env) * (level > env ? att : rel);
            if (env > 0.08f) x *= std::pow(env / 0.08f, -0.75f * cp);
            x *= 1.f + 0.8f * cp;
            // Doubler: zwei kurze, versetzte Kopien links und rechts
            dbl[w & 8191] = x;
            const float left = dbl[(w - d1) & 8191] * db, right = dbl[(w - d2) & 8191] * db;
            ++w;
            // Chorus: zwei langsam wandernde, leicht verstimmte Kopien (links/rechts)
            cbuf[cw & 8191] = x;
            cph += 6.2831853f * 0.8f / (float) sr;
            if (cph > 6.2831853f) cph -= 6.2831853f;
            auto tap = [this](float delaySamples) {
                float pos = (float) cw - delaySamples + 8192.f;
                int ip = (int) pos; float fr = pos - (float) ip;
                return cbuf[ip & 8191] * (1.f - fr) + cbuf[(ip + 1) & 8191] * fr;
            };
            const float cl = chorusMix * 0.7f * tap((float) sr * (0.020f + 0.006f * std::sin(cph)));
            const float cr = chorusMix * 0.7f * tap((float) sr * (0.020f + 0.006f * std::sin(cph + 1.5708f)));
            ++cw;
            float d = echo[(e + len - lag) % len];
            echo[e] = x + d * 0.35f;
            e = (e + 1) % echo.size();
            l[i] = x + d * ec + cl + (r ? left : 0.f);
            if (r) r[i] = x + d * ec + cr + right;
        }
        meterNote = tuner.shownNote.load();
        meterTarget = tuner.shownTarget.load();
        Reverb::Parameters rp;
        rp.roomSize = 0.7f; rp.damping = 0.4f; rp.wetLevel = rv * 0.35f; rp.dryLevel = 0.5f; rp.width = 1.f;
        reverb.setParameters(rp);
        if (r) reverb.processStereo(l, r, n); else reverb.processMono(l, n);
        b.applyGain(gain);
    }

    void applyPreset(int i) {
        current = jlimit(0, numPresets - 1, i);
        for (int k = 0; k < 14; ++k) {
            auto* par = state.getParameter(ids[k]);
            par->setValueNotifyingHost(par->convertTo0to1(presets[current].v[k]));
        }
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Knuspivocal"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 3.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    void getStateInformation(MemoryBlock& m) override {
        auto t = state.copyState(); t.setProperty("preset", current, nullptr);
        if (auto xml = t.createXml()) copyXmlToBinary(*xml, m);
    }
    void setStateInformation(const void* data, int size) override {
        if (auto xml = getXmlFromBinary(data, size)) {
            auto t = ValueTree::fromXml(*xml);
            current = t.getProperty("preset", 0);
            state.replaceState(t);
        }
    }

    AudioProcessorValueTreeState state;
    int current = 0;
    std::atomic<float> meterNote { 0.f }, meterTarget { 0.f };
private:
    Tuner tuner;
    IIRFilter hp, lp, low, mid, high;
    Reverb reverb;
    std::vector<float> echo;
    size_t e = 0, w = 0;
    std::array<float, 8192> dbl{}, cbuf{};
    size_t cw = 0;
    float cph = 0.f;
    float env = 0.f;
    double sr = 44100.0;
};

struct PurpleLook : LookAndFeel_V4 {
    Colour accent { 0xff9333ea };
    // Faerbt die urspruenglichen Lila-Toene auf die gewaehlte Farbe um
    Colour t(uint32 argb) const {
        const Colour base(0xff9333ea);
        return Colour(argb).withRotatedHue(accent.getHue() - base.getHue())
            .withMultipliedSaturation(accent.getSaturation() / base.getSaturation())
            .withMultipliedBrightness(jmax(0.35f, accent.getBrightness() / base.getBrightness()));
    }
    PurpleLook() { refresh(); }
    void refresh() {
        setColour(TextButton::buttonColourId, t(0xff2d1752));
        setColour(Slider::thumbColourId, t(0xffc084fc));
        setColour(Slider::trackColourId, t(0xff9333ea));
        setColour(Slider::backgroundColourId, t(0xff3b2566));
        setColour(Label::textColourId, t(0xffd9c8ff));
        setColour(Slider::textBoxTextColourId, Colours::white);
        setColour(Slider::textBoxOutlineColourId, Colours::transparentBlack);
        setColour(ComboBox::backgroundColourId, t(0xff2d1752));
        setColour(ComboBox::outlineColourId, t(0xff8b5cf6));
        setColour(ComboBox::textColourId, Colours::white);
        setColour(ComboBox::arrowColourId, t(0xffc084fc));
        setColour(PopupMenu::backgroundColourId, t(0xff1f1038));
        setColour(PopupMenu::highlightedBackgroundColourId, t(0xff7c3aed));
    }
    void drawRotarySlider(Graphics& g, int x, int y, int w, int h, float pos,
                          float start, float end, Slider&) override {
        auto c = Rectangle<int>(x, y, w, h).toFloat().getCentre();
        float r = (float) jmin(w, h) * 0.5f - 6.f, angle = start + pos * (end - start);
        PathStrokeType stroke(5.f, PathStrokeType::curved, PathStrokeType::rounded);
        Path track, value;
        track.addCentredArc(c.x, c.y, r, r, 0.f, start, end, true);
        value.addCentredArc(c.x, c.y, r, r, 0.f, start, angle, true);
        g.setColour(t(0xff3b2566)); g.strokePath(track, stroke);
        g.setColour(t(0x55c084fc)); g.strokePath(value, PathStrokeType(10.f));
        g.setColour(t(0xffc084fc)); g.strokePath(value, stroke);
        float k = r - 9.f;
        g.setGradientFill(ColourGradient(t(0xff5b2fa8), c.x, c.y - k, t(0xff1d0d38), c.x, c.y + k, false));
        g.fillEllipse(c.x - k, c.y - k, k * 2.f, k * 2.f);
        auto tip = c.getPointOnCircumference(k - 5.f, angle);
        g.setColour(Colours::white); g.fillEllipse(tip.x - 3.f, tip.y - 3.f, 6.f, 6.f);
    }
};

struct SettingsPanel : Component, private ChangeListener {
    ColourSelector picker { ColourSelector::showSliders | ColourSelector::showColourspace };
    TextButton swatch[8];
    Slider speed, dim;
    TextButton image { "Bild waehlen" }, clear { "Bild entfernen" }, reset { "Zuruecksetzen" }, close { "Fertig" };
    std::function<void(Colour)> onColour;

    SettingsPanel() {
        static const uint32 colours[8] = { 0xff9333ea, 0xffec4899, 0xffef4444, 0xfff97316,
                                           0xff22c55e, 0xff06b6d4, 0xff3b82f6, 0xff9ca3af };
        for (int i = 0; i < 8; ++i) {
            const Colour c(colours[i]);
            swatch[i].setColour(TextButton::buttonColourId, c);
            swatch[i].onClick = [this, c] { picker.setCurrentColour(c); };
            addAndMakeVisible(swatch[i]);
        }
        for (auto* c : std::initializer_list<Component*> { &picker, &speed, &dim, &image, &clear, &reset, &close })
            addAndMakeVisible(c);
        speed.setRange(0.0, 3.0, 0.1);
        speed.setTextValueSuffix(" x");
        dim.setRange(0.0, 90.0, 1.0);
        dim.setTextValueSuffix(" %");
        picker.setColour(ColourSelector::backgroundColourId, Colours::transparentBlack);
        picker.addChangeListener(this);
        reset.onClick = [this] {
            picker.setCurrentColour(Colour(0xff9333ea));
            speed.setValue(1.0);
            dim.setValue(45.0);
            clear.triggerClick();
        };
        close.onClick = [this] {
            auto b = getBounds();
            Desktop::getInstance().getAnimator().animateComponent(this, b.reduced(70, 45).translated(0, 30), 0.f, 220, false, 1.0, 1.0);
            Timer::callAfterDelay(240, [safe = SafePointer<Component>(this)] { if (safe != nullptr) safe->setVisible(false); });
        };
    }
    ~SettingsPanel() override { picker.removeChangeListener(this); }
    void changeListenerCallback(ChangeBroadcaster*) override { if (onColour) onColour(picker.getCurrentColour()); }

    void paint(Graphics& g) override {
        auto area = getLocalBounds().toFloat().reduced(1.f);
        g.setColour(picker.getCurrentColour().withMultipliedBrightness(0.18f).withAlpha(0.96f));
        g.fillRoundedRectangle(area, 18.f);
        g.setColour(picker.getCurrentColour());
        g.drawRoundedRectangle(area, 18.f, 2.f);
        g.setColour(Colours::white);
        g.setFont(Font(FontOptions(22.f, Font::bold)));
        g.drawText("Einstellungen", 30, 16, 300, 28, Justification::centredLeft);
        g.setFont(Font(FontOptions(14.f)));
        g.drawText("Farbe", 30, 54, 200, 20, Justification::centredLeft);
        g.drawText("Hintergrund", 440, 54, 200, 20, Justification::centredLeft);
        g.drawText("Animations-Tempo", 440, 130, 280, 20, Justification::centredLeft);
        g.drawText("Bild abdunkeln", 440, 200, 280, 20, Justification::centredLeft);
    }
    void resized() override {
        for (int i = 0; i < 8; ++i) swatch[i].setBounds(30 + i * 47, 78, 40, 30);
        picker.setBounds(24, 118, 384, 262);
        image.setBounds(440, 80, 140, 34);
        clear.setBounds(590, 80, 140, 34);
        speed.setBounds(440, 154, 290, 30);
        dim.setBounds(440, 224, 290, 30);
        reset.setBounds(440, 290, 290, 32);
        close.setBounds(440, 332, 290, 42);
    }
};

class Editor : public AudioProcessorEditor, private Timer {
public:
    explicit Editor(RapTune& p) : AudioProcessorEditor(p), proc(p) {
        setLookAndFeel(&look);
        for (int i = 0; i < numPresets; ++i) {
            auto& b = button[i];
            b.setButtonText(String(presets[i].name).replace(" Style", "").replace(" Tune", ""));
            b.setClickingTogglesState(true);
            b.setRadioGroupId(1);
            b.setColour(TextButton::buttonColourId, look.t(0xff2d1752));
            b.setColour(TextButton::buttonOnColourId, look.t(0xff9333ea));
            b.setToggleState(i == proc.current, dontSendNotification);
            b.onClick = [this, i] {
                press[i] = 0.f; startTimerHz(30);
                if (button[i].getToggleState()) startPresetAnim(i);
            };
            b.setAlpha(0.f); // Start unsichtbar, ploppt dann auf
            addAndMakeVisible(b);
        }
        const char* choiceIds[] = { "key", "scale" };
        for (int i = 0; i < 2; ++i) {
            auto* c = dynamic_cast<AudioParameterChoice*>(proc.state.getParameter(choiceIds[i]));
            box[i].addItemList(c->choices, 1);
            addAndMakeVisible(box[i]);
            boxAtt[i] = std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment>(proc.state, choiceIds[i], box[i]);
        }
        static const char* shown[] = { "Retune", "St\xc3\xa4rke", "Verzerrung", "Tiefen-Filter",
                                       "H\xc3\xb6hen-Filter", "Delay", "Reverb", "Lautst\xc3\xa4rke",
                                       "Bass", "Mitten", "H\xc3\xb6hen", "Delay-Zeit",
                                       "Kompressor", "Doubler", "Referenz", "Vibrato", "Vib-Tempo", "Chorus" };
        static const char* units[] = { " ms", " %", " %", " Hz", " Hz", " %", " %", " dB", " dB", " dB", " dB", " ms", " %", " %", " Hz", " ct", " Hz", " %" };
        for (int i = 0; i < 18; ++i) {
            knob[i].setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
            knob[i].setTextBoxStyle(Slider::TextBoxBelow, false, 90, 18);
            label[i].setText(String::fromUTF8(shown[i]), dontSendNotification);
            label[i].setJustificationType(Justification::centred);
            addAndMakeVisible(knob[i]); addAndMakeVisible(label[i]);
            att[i] = std::make_unique<AudioProcessorValueTreeState::SliderAttachment>(proc.state, ids[i], knob[i]);
            const char* unit = units[i];
            knob[i].textFromValueFunction = [unit](double v) { return String(roundToInt(v)) + unit; };
            knob[i].updateText();
        }
        for (int i = 0; i < 2; ++i)
            box[i].onChange = [this, i] { pulsing = i; pulse = 1.f; startTimerHz(30); };
        for (int j = 0; j < 12; ++j) {
            noteBtn[j].setButtonText(noteNames[j]);
            noteBtn[j].setClickingTogglesState(true);
            addAndMakeVisible(noteBtn[j]);
            noteAtt[j] = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment>(proc.state, noteIds[j], noteBtn[j]);
        }
        bypassBtn.setClickingTogglesState(true);
        addAndMakeVisible(bypassBtn);
        bypassAtt = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment>(proc.state, "bypass", bypassBtn);
        setSize(1056, 580);
        auto& tree = proc.state.state;
        look.accent = Colour::fromString(tree.getProperty("accent", "ff9333ea").toString());
        const String saved = tree.getProperty("image", "").toString();
        if (saved.isNotEmpty()) loadBackground(File(saved));
        panel.picker.setCurrentColour(look.accent, dontSendNotification);
        panel.speed.setValue(tree.getProperty("speed", 1.0), dontSendNotification);
        panel.dim.setValue(tree.getProperty("dim", 45.0), dontSendNotification);
        panel.speed.onValueChange = [this] { proc.state.state.setProperty("speed", panel.speed.getValue(), nullptr); };
        panel.dim.onValueChange = [this] {
            proc.state.state.setProperty("dim", panel.dim.getValue(), nullptr);
            repaint();
        };
        panel.onColour = [this](Colour c) {
            look.accent = c;
            proc.state.state.setProperty("accent", c.toString(), nullptr);
            applyTheme();
        };
        panel.image.onClick = [this] {
            chooser = std::make_unique<FileChooser>("Bild waehlen", File(), "*.png;*.jpg;*.jpeg;*.gif");
            chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles,
                                 [this](const FileChooser& f) {
                auto file = f.getResult();
                if (loadBackground(file)) {
                    proc.state.state.setProperty("image", file.getFullPathName(), nullptr);
                    repaint();
                }
            });
        };
        panel.clear.onClick = [this] {
            bg = {};
            frames.clear();
            proc.state.state.setProperty("image", "", nullptr);
            repaint();
        };
        settings.onClick = [this] {
            // Einblenden: Fenster waechst aus der Mitte und wird sichtbar
            const auto target = Rectangle<int>(148, 90, 760, 400);
            panel.setBounds(target.reduced(70, 45).translated(0, 30));
            panel.setAlpha(0.f);
            panel.setVisible(true);
            panel.toFront(false);
            Desktop::getInstance().getAnimator().animateComponent(&panel, target, 1.f, 320, false, 0.0, 1.0);
        };
        addAndMakeVisible(settings);
        addChildComponent(panel);
        panel.setBounds(148, 90, 760, 400);
        applyTheme();
        startTimerHz(30);
    }
    ~Editor() override { stopPresetAnim(); setLookAndFeel(nullptr); }

    void paint(Graphics& g) override {
        g.fillAll(look.t(0xff140828));
        if (bg.isValid()) {
            g.drawImage(bg, getLocalBounds().toFloat(), RectanglePlacement::fillDestination);
            g.fillAll(Colours::black.withAlpha((float) panel.dim.getValue() * 0.01f));
        }
        // Animierte Lichtflecken in der gewaehlten Farbe (nur ohne eigenes Bild)
        const Colour glow[] = { look.t(0xaa7c3aed), look.t(0x88c026d3), look.t(0x886d28d9) };
        for (int i = 0; i < 3 && ! bg.isValid(); ++i) { // bei eigenem Bild keine Animation
            float t = phase * (0.5f + 0.2f * (float) i) + (float) i * 2.1f;
            float x = 528.f + 440.f * std::sin(t), y = 290.f + 240.f * std::cos(t * 0.8f);
            g.setGradientFill(ColourGradient(glow[i], x, y, glow[i].withAlpha(0.f), x + 280.f, y, true));
            g.fillAll();
        }
        // Noten-Leiste mit Anzeige der erkannten Stimme
        g.setColour(look.accent.withAlpha(0.22f));
        g.fillRoundedRectangle(16.f, 492.f, 1024.f, 78.f, 14.f);
        g.setColour(look.t(0xffd9c8ff));
        g.setFont(Font(FontOptions(14.f, Font::bold)));
        g.drawText("NOTEN (aus = wird nicht getroffen)", 28, 496, 400, 22, Justification::centredLeft);
        const float heard = proc.meterNote.load(), aim = proc.meterTarget.load();
        String meter = "Erkannt: -";
        if (heard > 0.f) {
            auto name = [](int m) { return String(noteNames[((m % 12) + 12) % 12]) + String(m / 12 - 1); };
            meter = "Erkannt: " + name(roundToInt(heard)) + " " + String(roundToInt((heard - std::round(heard)) * 100.f)) + " ct";
            if (aim > 0.f) meter += "   >   Ziel: " + name(roundToInt(aim));
        }
        g.drawText(meter, 560, 496, 464, 22, Justification::centredRight);
        // Name in Lila mit hin- und herlaufendem Glanz
        const float shine = 100.f + 110.f * std::sin(phase * 3.f);
        ColourGradient shineFill(look.t(0xffa855f7), shine - 70.f, 0.f, look.t(0xffa855f7), shine + 70.f, 0.f, false);
        shineFill.addColour(0.5, look.t(0xfff5d0fe));
        g.setGradientFill(shineFill);
        g.setFont(Font(FontOptions(28.f, Font::bold)));
        g.drawFittedText("Knuspivocal", 18, 16, 300, 34, Justification::centredLeft, 1);
        static const char* titles[] = { "TUNE", "KLANG", "EQUALIZER", "EFFEKTE", "VOCAL", "PITCH" };
        g.setFont(Font(FontOptions(15.f, Font::bold)));
        for (int c = 0; c < 6; ++c) {
            int x = 16 + c * 172;
            g.setColour(look.accent.withAlpha(0.22f));
            g.fillRoundedRectangle((float) x, 116.f, 164.f, 368.f, 14.f);
            g.setColour(look.t(0xffc084fc));
            g.drawText(titles[c], x, 122, 164, 22, Justification::centred);
        }
    }

    // Leuchtring, der nach einer Key-/Tonleiter-Wahl nach aussen verblasst
    void paintOverChildren(Graphics& g) override {
        if (pulse <= 0.f) return;
        g.setColour(look.t(0xffc084fc).withAlpha(pulse));
        g.drawRoundedRectangle(box[pulsing].getBounds().toFloat().expanded((1.f - pulse) * 10.f),
                               8.f, 1.f + 3.f * pulse);
    }

    void resized() override {
        settings.setBounds(712, 18, 120, 30);
        bypassBtn.setBounds(584, 18, 114, 30);
        for (int j = 0; j < 12; ++j) noteBtn[j].setBounds(24 + j * 85, 526, 80, 38);
        box[0].setBounds(846, 18, 70, 30);
        box[1].setBounds(924, 18, 116, 30);
        for (int i = 0; i < numPresets; ++i) button[i].setBounds(16 + i * 205, 66, 200, 34);
        static const int order[18] = { 0, 1, 7, 2, 3, 4, 8, 9, 10, 5, 11, 6, 12, 13, 17, 14, 15, 16 };
        for (int n = 0; n < 18; ++n) {
            int i = order[n];
            if (i < 0) continue;
            int x = 16 + (n / 3) * 172, y = 150 + (n % 3) * 110;
            label[i].setBounds(x, y, 164, 18);
            knob[i].setBounds(x, y + 18, 164, 88);
        }
    }
private:
    // Preset-Wechsel: Regler laufen spaltenweise (versetzt) auf die neuen Werte
    void startPresetAnim(int idx) {
        stopPresetAnim();
        proc.current = jlimit(0, numPresets - 1, idx);
        for (int k = 0; k < 18; ++k) {
            auto* par = proc.state.getParameter(ids[k]);
            par->beginChangeGesture();
            from[k] = par->getValue();
            to[k] = par->convertTo0to1(presets[proc.current].v[k]);
        }
        animTime = 0.f;
        animating = true;
    }
    void stopPresetAnim() {
        if (! animating) return;
        animating = false;
        for (int k = 0; k < 18; ++k) {
            proc.state.getParameter(ids[k])->endChangeGesture();
            knob[k].setTransform({});
        }
    }
    void stepPresetAnim() {
        static const int colOf[18] = { 0, 0, 1, 1, 1, 3, 3, 0, 2, 2, 2, 3, 4, 4, 5, 5, 5, 4 };
        animTime += 1.f / 30.f;
        bool done = true;
        for (int k = 0; k < 18; ++k) {
            float t = jlimit(0.f, 1.f, (animTime - (float) colOf[k] * 0.07f) / 0.45f);
            float e = 1.f - std::pow(1.f - t, 3.f);
            proc.state.getParameter(ids[k])->setValueNotifyingHost(from[k] + (to[k] - from[k]) * e);
            float sc = 1.f + 0.14f * std::sin(t * MathConstants<float>::pi);
            auto c = knob[k].getBounds().toFloat().getCentre();
            knob[k].setTransform(AffineTransform::scale(sc, sc, c.x, c.y));
            done = done && t >= 1.f;
        }
        if (done) stopPresetAnim();
    }
    bool animating = false;
    float animTime = 0.f, from[18] {}, to[18] {};

    void timerCallback() override {
        if (animating) stepPresetAnim();
        phase += 0.025f * (float) panel.speed.getValue();
        if (frames.size() > 1) {
            elapsed += 1000.f / 30.f;
            while (elapsed >= (float) durations[frame]) {
                elapsed -= (float) durations[frame];
                frame = (frame + 1) % frames.size();
            }
            bg = frames[frame];
        }
        pulse = jmax(0.f, pulse - 0.08f);
        age += 1.f / 30.f;
        for (int i = 0; i < numPresets; ++i) {
            press[i] = jmin(1.f, press[i] + 0.1f);
            // Aufploppen nacheinander (mit Ueberschwingen), Wackeln beim Klick
            float t = jlimit(0.f, 1.f, (age - (float) i * 0.08f) / 0.35f), u = t - 1.f;
            float pop = 1.f + 2.7f * u * u * u + 1.7f * u * u;
            float bounce = 1.f - 0.18f * (1.f - press[i]) * std::cos(press[i] * 9.f);
            float k = jmax(0.05f, pop * bounce);
            auto c = button[i].getBounds().toFloat().getCentre();
            button[i].setTransform(AffineTransform::scale(k, k, c.x, c.y));
            button[i].setAlpha(jmin(1.f, t * 3.f));
        }
        repaint();
    }
    // Laedt PNG/JPG als Standbild und GIFs mit allen Einzelbildern
    bool loadBackground(const File& file) {
        if (! file.existsAsFile() || file.getSize() > 15 * 1024 * 1024) return false;
        if (! file.hasFileExtension("gif")) {
            auto img = ImageFileFormat::loadFrom(file);
            if (img.isNull()) return false;
            frames.clear();
            bg = img;
            return true;
        }
        MemoryBlock data;
        if (! file.loadFileAsData(data)) return false;
        int* delays = nullptr;
        int w = 0, h = 0, count = 0, comp = 0;
        auto* pixels = stbi_load_gif_from_memory(static_cast<const stbi_uc*>(data.getData()), (int) data.getSize(),
                                                 &delays, &w, &h, &count, &comp, 4);
        if (pixels == nullptr) return false;
        frames.clear();
        durations.clear();
        const float scale = jmin(1.f, jmax(1056.f / (float) w, 580.f / (float) h));
        for (int f = 0; f < jmin(count, 150); ++f) {
            Image img(Image::ARGB, w, h, true);
            {
                Image::BitmapData out(img, Image::BitmapData::writeOnly);
                const auto* src = pixels + (size_t) f * (size_t) w * (size_t) h * 4;
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x, src += 4)
                        out.setPixelColour(x, y, Colour(src[0], src[1], src[2], src[3]));
            }
            frames.push_back(img.rescaled(jmax(1, roundToInt((float) w * scale)), jmax(1, roundToInt((float) h * scale))));
            durations.push_back(delays != nullptr && delays[f] > 10 ? delays[f] : 100);
        }
        stbi_image_free(pixels);
        stbi_image_free(delays);
        if (frames.empty()) return false;
        frame = 0;
        elapsed = 0.f;
        bg = frames[0];
        return true;
    }
    void applyTheme() {
        look.refresh();
        for (auto& b : button) {
            b.setColour(TextButton::buttonColourId, look.t(0xff2d1752));
            b.setColour(TextButton::buttonOnColourId, look.t(0xff9333ea));
        }
        settings.setColour(TextButton::buttonColourId, look.t(0xff2d1752));
        for (auto& b : noteBtn) {
            b.setColour(TextButton::buttonColourId, look.t(0xff2d1752));
            b.setColour(TextButton::buttonOnColourId, look.t(0xff9333ea));
        }
        bypassBtn.setColour(TextButton::buttonColourId, look.t(0xff2d1752));
        bypassBtn.setColour(TextButton::buttonOnColourId, Colour(0xffdc2626));
        sendLookAndFeelChange();
        panel.repaint();
        repaint();
    }
    float age = 0.f, phase = 0.f;
    float press[numPresets] = { 1.f, 1.f, 1.f, 1.f, 1.f };
    float pulse = 0.f;
    int pulsing = 0;
    PurpleLook look;
    RapTune& proc;
    TextButton settings { "Einstellungen" };
    SettingsPanel panel;
    Image bg;
    std::vector<Image> frames;
    std::vector<int> durations;
    size_t frame = 0;
    float elapsed = 0.f;
    std::unique_ptr<FileChooser> chooser;
    TextButton button[numPresets];
    ComboBox box[2];
    Slider knob[18];
    Label label[18];
    std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> boxAtt[2];
    std::unique_ptr<AudioProcessorValueTreeState::SliderAttachment> att[18];
    TextButton noteBtn[12], bypassBtn { "Bypass" };
    std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> noteAtt[12], bypassAtt;
};

AudioProcessorEditor* RapTune::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new RapTune(); }
