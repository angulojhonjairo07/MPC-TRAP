#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_extra/juce_gui_extra.h>
#include <BinaryData.h>

constexpr int kTracks = 10;
struct Event { double pos; float vel; float semi; };
struct Track { float gain = 0, pan = 0; std::vector<Event> events; };
struct Pattern { double bpm = 100, len = 32; bool sync = true; float punch = 0.5f; Track tracks[kTracks]; };
struct Sample { juce::AudioBuffer<float> data; double rate = 44100; };
struct Voice { bool on = false; double pos = 0, inc = 1; float vel = 0; };
struct Trigger { int offset, track; float vel, semi; };

class Processor : public juce::AudioProcessor
{
public:
    Processor() : AudioProcessor(BusesProperties().withOutput("Out", juce::AudioChannelSet::stereo(), true))
    { triggers.reserve(2048); }

    std::atomic<int> step { -1 };
    std::atomic<double> hostBpm { 0 };
    std::atomic<bool> uiPlay { false };
    int editorW = 1240, editorH = 780;

    void setPattern(const juce::String& json)
    {
        auto v = juce::JSON::parse(json);
        Pattern p;
        p.bpm = v["bpm"]; p.len = juce::jmax(1.0, (double) v["len"]);
        p.sync = v["sync"]; p.punch = (float) v["punch"];
        for (int i = 0; i < kTracks; ++i)
        {
            auto t = v["t"][i];
            p.tracks[i].gain = (float) t["g"]; p.tracks[i].pan = (float) t["p"];
            if (auto* list = t["e"].getArray())
                for (auto& e : *list)
                    p.tracks[i].events.push_back({ (double) e[0], (float) e[1], (float) e[2] });
        }
        const juce::SpinLock::ScopedLockType l(lock);
        std::swap(pattern, p);
    }

    // PCM 16 bits estéreo intercalado, en base64
    void setSample(int track, double rate, const juce::String& base64)
    {
        if (track < 0 || track >= kTracks) return;
        juce::MemoryOutputStream raw;
        std::unique_ptr<Sample> s;
        if (base64.isNotEmpty() && juce::Base64::convertFromBase64(raw, base64))
        {
            const int frames = (int) raw.getDataSize() / 4;
            auto* pcm = static_cast<const int16_t*>(raw.getData());
            s = std::make_unique<Sample>();
            s->rate = rate; s->data.setSize(2, frames);
            for (int c = 0; c < 2; ++c)
                for (int n = 0; n < frames; ++n)
                    s->data.setSample(c, n, pcm[n * 2 + c] / 32768.0f);
        }
        const juce::SpinLock::ScopedLockType l(lock);
        std::swap(samples[track], s);
        voices[track].on = false;
    }

    void prepareToPlay(double sr, int) override { sampleRate = sr; }
    void releaseResources() override {}

    void processBlock(juce::AudioBuffer<float>& out, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        out.clear();
        const juce::SpinLock::ScopedTryLockType l(lock);
        if (! l.isLocked()) return;

        bool hostPlaying = false; double ppq = 0, host = 0;
        if (auto* head = getPlayHead())
            if (auto info = head->getPosition())
            {
                hostPlaying = info->getIsPlaying();
                ppq = info->getPpqPosition().orFallback(0.0);
                host = info->getBpm().orFallback(0.0);
            }
        const bool standalone = wrapperType == wrapperType_Standalone;
        if (standalone) { hostPlaying = false; host = 0; }
        hostBpm = host;

        const double bpm = (pattern.sync && host > 0) ? host : pattern.bpm;
        const double inc = bpm * 4.0 / 60.0 / sampleRate;   // pasos de 1/16 por muestra
        const double len = pattern.len;
        const int num = out.getNumSamples();
        triggers.clear();

        if (hostPlaying || uiPlay)
        {
            const double start = std::fmod(juce::jmax(0.0, hostPlaying ? ppq * 4.0 : clock), len);
            clock = start + num * inc;
            step = (int) start;
            for (int t = 0; t < kTracks; ++t)
                for (auto& e : pattern.tracks[t].events)
                {
                    double d = e.pos - start;
                    if (d < -1.0e-9) d += len;
                    const int offset = juce::jmax(0, (int) (d / inc));
                    if (offset < num && triggers.size() < triggers.capacity())
                        triggers.push_back({ offset, t, e.vel, e.semi });
                }
            std::sort(triggers.begin(), triggers.end(),
                      [](const Trigger& a, const Trigger& b) { return a.offset < b.offset; });
        }
        else { clock = 0; step = -1; }

        size_t next = 0;
        const float k = 1.0f + pattern.punch * 5.0f;
        for (int n = 0; n < num; ++n)
        {
            for (; next < triggers.size() && triggers[next].offset == n; ++next)
            {
                const auto& tr = triggers[next];
                if (! samples[tr.track]) continue;
                voices[tr.track] = { true, 0.0, std::pow(2.0, tr.semi / 12.0) * samples[tr.track]->rate / sampleRate, tr.vel };
                if (tr.track == 2) voices[3].on = false;          // el hi-hat cerrado corta al abierto
            }
            for (int t = 0; t < kTracks; ++t)
            {
                auto& v = voices[t];
                if (! v.on || ! samples[t]) continue;
                const auto& data = samples[t]->data;
                const int i = (int) v.pos;
                if (i + 1 >= data.getNumSamples()) { v.on = false; continue; }
                const float frac = (float) (v.pos - i);
                const float pan = pattern.tracks[t].pan;
                for (int c = 0; c < out.getNumChannels() && c < 2; ++c)
                {
                    float x = data.getSample(c, i) * (1.0f - frac) + data.getSample(c, i + 1) * frac;
                    x *= v.vel * pattern.tracks[t].gain;
                    if (t == 4) x = std::tanh(k * x) / std::tanh(k);
                    out.addSample(c, n, x * (c == 0 ? juce::jmin(1.0f, 1.0f - pan) : juce::jmin(1.0f, 1.0f + pan)));
                }
                v.pos += v.inc;
            }
        }
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "DJ JHOON RITMOS TB"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 2.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}

private:
    juce::SpinLock lock;
    Pattern pattern;
    std::unique_ptr<Sample> samples[kTracks];
    Voice voices[kTracks];
    std::vector<Trigger> triggers;
    double sampleRate = 44100, clock = 0;
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit Editor(Processor& p) : AudioProcessorEditor(p), proc(p), web(options())
    {
        addAndMakeVisible(web);
        setResizable(true, true);
        setResizeLimits(700, 450, 2600, 1700);
        setSize(proc.editorW, proc.editorH);
        web.goToURL(juce::WebBrowserComponent::getResourceProviderRoot());
        startTimerHz(30);
    }
    // franja libre abajo para que se vea la esquina de redimensionar
    void resized() override
    {
        web.setBounds(getLocalBounds().withTrimmedBottom(16));
        proc.editorW = getWidth(); proc.editorH = getHeight();
    }

private:
    juce::WebBrowserComponent::Options options()
    {
        using Web = juce::WebBrowserComponent;
        using Args = juce::Array<juce::var>;
        using Done = Web::NativeFunctionCompletion;
        return Web::Options{}
            .withBackend(Web::Options::Backend::webview2)
            .withWinWebView2Options(Web::Options::WinWebView2{}.withUserDataFolder(
                juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("DJJhoonRitmosTB")))
            .withKeepPageLoadedWhenBrowserIsHidden()
            .withNativeIntegrationEnabled()
            .withNativeFunction("pattern", [this](const Args& a, Done done) { proc.setPattern(a[0].toString()); done({}); })
            .withNativeFunction("sample", [this](const Args& a, Done done) { proc.setSample((int) a[0], (double) a[1], a[2].toString()); done({}); })
            .withNativeFunction("transport", [this](const Args& a, Done done) { proc.uiPlay = (bool) a[0]; done({}); })
            .withNativeFunction("dragMidi", [this](const Args& a, Done done)
            {
                juce::MemoryOutputStream bytes;
                auto file = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("DJ_JHOON_patron.mid");
                if (juce::Base64::convertFromBase64(bytes, a[0].toString())
                    && file.replaceWithData(bytes.getData(), bytes.getDataSize()))
                    juce::DragAndDropContainer::performExternalDragDropOfFiles({ file.getFullPathName() }, false, this);
                done({});
            })
            .withResourceProvider([](const juce::String&) -> std::optional<Web::Resource>
            {
                auto* d = reinterpret_cast<const std::byte*>(BinaryData::index_html);
                return Web::Resource { { d, d + BinaryData::index_htmlSize }, "text/html" };
            });
    }
    void timerCallback() override
    {
        const int s = proc.step;
        if (s != lastStep) { lastStep = s; web.evaluateJavascript("mark(" + juce::String(s) + ")"); }
        const double h = proc.hostBpm;
        if (h > 0) web.evaluateJavascript("if(S.sync&&S.bpm!==" + juce::String(h) + ")setBpm(" + juce::String(h) + ")");
    }
    Processor& proc;
    juce::WebBrowserComponent web;
    int lastStep = -2;
};

juce::AudioProcessorEditor* Processor::createEditor() { return new Editor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
