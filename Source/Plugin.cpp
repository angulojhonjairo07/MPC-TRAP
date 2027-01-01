#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_extra/juce_gui_extra.h>
#include <BinaryData.h>
#include <map>

constexpr int kTracks = 16;
struct Event { double pos; float vel; float semi; };
struct Track { float gain = 0, pan = 0, tune = 0; std::vector<Event> events; };
struct Pattern { double bpm = 100, len = 32; bool sync = true, multi = false; float punch = 0.5f, hum = 0.0f; Track tracks[kTracks]; };
struct Sample { juce::AudioBuffer<float> data; double rate = 44100; };
struct Voice { bool on = false; double pos = 0, inc = 1; float vel = 0; };
struct Trigger { int offset, track; float vel, semi; };
struct Hit { int track, step; float vel, semi; };

class Processor : public juce::AudioProcessor
{
public:
    Processor() : AudioProcessor(buses())
    {
        triggers.reserve(2048);
        recorded.reserve(256);
        const auto size = juce::StringArray::fromTokens(setting("tam_tb.txt").loadFileAsString(), " ", "");
        if (size.size() == 2) { editorW = size[0].getIntValue(); editorH = size[1].getIntValue(); }
    }
    static juce::File setting(const juce::String& name)
    {
        auto dir = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("DJ JHOON");
        dir.createDirectory();
        return dir.getChildFile(name);
    }
    using MidiGroups = std::vector<std::pair<juce::String, juce::Array<juce::File>>>;
    // carpetas y archivos MIDI del usuario, agrupados por carpeta
    static MidiGroups midiGroups()
    {
        juce::StringArray paths;
        paths.addLines(setting("midi_tb.txt").loadFileAsString());
        paths.removeEmptyStrings();
        std::map<juce::String, juce::Array<juce::File>> groups;
        for (auto& path : paths)
        {
            const juce::File item(path);
            if (item.isDirectory())
            {
                for (auto& f : item.findChildFiles(juce::File::findFiles, true, "*.mid;*.midi"))
                {
                    const auto parent = f.getParentDirectory();
                    auto name = item.getFileName();
                    if (parent != item) name << " / " << parent.getRelativePathFrom(item).replaceCharacter('\\', '/');
                    groups[name].add(f);
                }
            }
            else if (item.existsAsFile()) groups["Archivos sueltos"].add(item);
        }
        MidiGroups out;
        for (auto& g : groups) { g.second.sort(); out.push_back({ g.first, g.second }); }
        return out;
    }
    static juce::Array<juce::File> presetFiles()
    {
        auto list = setting("presets").findChildFiles(juce::File::findFiles, false, "*.json");
        list.sort();
        return list;
    }
    // carpeta de exportación elegida para "MIDI", "Stems" o "WAV"
    static juce::File exportDir(const juce::String& kind)
    {
        const auto path = setting("export_" + kind + ".txt").loadFileAsString().trim();
        if (juce::File::isAbsolutePath(path)) return juce::File(path);
        return juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("DJ JHOON Exports/" + kind);
    }

    // salida 1 = mezcla; salidas 2 a 11 = un sonido cada una
    static BusesProperties buses()
    {
        const auto st = juce::AudioChannelSet::stereo();
        auto p = BusesProperties().withOutput("Master", st, true);
        for (auto* n : { "Kick", "Snare", "Hi-Hat", "Open Hat", "808", "Perc", "Rim", "Shaker", "Perc 2", "Perc 3", "Clap", "Tom", "Conga", "Crash", "Ride", "Cowbell" })
            p = p.withOutput(n, st, true);
        return p;
    }
    bool isBusesLayoutSupported(const BusesLayout& layout) const override
    {
        if (layout.getMainOutputChannelSet() != juce::AudioChannelSet::stereo()) return false;
        for (auto& set : layout.outputBuses)
            if (! set.isDisabled() && set != juce::AudioChannelSet::stereo()) return false;
        return true;
    }

    std::atomic<bool> recording { false };
    std::vector<Hit> takeRecorded()
    {
        std::vector<Hit> out;
        out.reserve(256);
        const juce::SpinLock::ScopedLockType l(lock);
        out.insert(out.end(), recorded.begin(), recorded.end());
        recorded.clear();
        return out;
    }

    // audio de cada pista (vacío si no suena), igual que la reproducción
    std::vector<juce::AudioBuffer<float>> renderTracks(int reps)
    {
        std::vector<juce::AudioBuffer<float>> result((size_t) kTracks);
        const double bpm = (pattern.sync && hostBpm > 0) ? hostBpm.load() : pattern.bpm;
        const double inc = bpm * 4.0 / 60.0 / sampleRate, len = pattern.len;
        const double maxLate = pattern.hum * 0.012 * bpm * 4.0 / 60.0;
        const int total = (int) (len * reps / inc + 2.0 * sampleRate);
        const float k = 1.0f + pattern.punch * 5.0f;

        auto hitsOf = [&](int t)
        {
            std::vector<Trigger> list;
            const auto& events = pattern.tracks[t].events;
            for (int c = 0; c < reps; ++c)
                for (int i = 0; i < (int) events.size(); ++i)
                {
                    const auto& e = events[(size_t) i];
                    const double when = e.pos + c * len + noise(t, i, c) * maxLate;
                    const float softer = 1.0f - (float) noise(t + 31, i, c) * 0.3f * pattern.hum;
                    list.push_back({ (int) (when / inc), t, e.vel * softer, e.semi });
                }
            std::sort(list.begin(), list.end(), [](const Trigger& x, const Trigger& y) { return x.offset < y.offset; });
            return list;
        };

        for (int t = 0; t < kTracks; ++t)
        {
            const auto list = hitsOf(t);
            if (list.empty() || ! samples[t] || pattern.tracks[t].gain <= 0) continue;
            const auto cuts = t == 3 ? hitsOf(2) : std::vector<Trigger>();
            auto& out = result[(size_t) t];
            out.setSize(2, total);
            out.clear();
            const auto& data = samples[t]->data;
            const float pan = pattern.tracks[t].pan;
            Voice v;
            size_t next = 0, cut = 0;
            for (int n = 0; n < total; ++n)
            {
                for (; cut < cuts.size() && cuts[cut].offset <= n; ++cut) v.on = false;
                for (; next < list.size() && list[next].offset <= n; ++next)
                    v = { true, 0.0, std::pow(2.0, list[next].semi / 12.0) * samples[t]->rate / sampleRate, list[next].vel };
                if (! v.on) continue;
                const int i = (int) v.pos;
                if (i + 1 >= data.getNumSamples()) { v.on = false; continue; }
                const float frac = (float) (v.pos - i);
                for (int c = 0; c < 2; ++c)
                {
                    float x = (data.getSample(c, i) * (1.0f - frac) + data.getSample(c, i + 1) * frac) * v.vel * pattern.tracks[t].gain;
                    if (t == 4) x = std::tanh(k * x) / std::tanh(k);
                    out.setSample(c, n, x * juce::jmin(1.0f, c == 0 ? 1.0f - pan : 1.0f + pan));
                }
                v.pos += v.inc;
            }
        }
        return result;
    }
    bool writeWav(const juce::File& file, const juce::AudioBuffer<float>& buffer)
    {
        file.getParentDirectory().createDirectory();
        auto stream = file.createOutputStream();
        if (stream == nullptr) return false;
        juce::WavAudioFormat format;
        std::unique_ptr<juce::AudioFormatWriter> writer(format.createWriterFor(stream.get(), sampleRate, 2, 24, {}, 0));
        if (writer == nullptr) return false;
        stream.release();
        return writer->writeFromAudioSampleBuffer(buffer, 0, buffer.getNumSamples());
    }

    std::atomic<int> step { -1 };
    std::atomic<double> hostBpm { 0 };
    std::atomic<bool> uiPlay { false };
    juce::CriticalSection stateLock;
    juce::String uiState, patternJson, sampleData[kTracks];
    double sampleRates[kTracks] {};

    static juce::File folderList()
    {
        return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("DJ JHOON/carpetas_tb.txt");
    }
    static juce::StringArray folders()
    {
        juce::StringArray a; a.addLines(folderList().loadFileAsString()); a.removeEmptyStrings(); return a;
    }
    static void saveFolders(const juce::StringArray& a)
    {
        folderList().getParentDirectory().createDirectory();
        folderList().replaceWithText(a.joinIntoString("\n"));
    }
    juce::String stateJson()
    {
        const juce::ScopedLock sl(stateLock);
        auto* o = new juce::DynamicObject();
        juce::Array<juce::var> list;
        for (int i = 0; i < kTracks; ++i)
        {
            auto* t = new juce::DynamicObject();
            t->setProperty("rate", sampleRates[i]); t->setProperty("data", sampleData[i]);
            list.add(juce::var(t));
        }
        o->setProperty("ui", uiState); o->setProperty("s", list); o->setProperty("play", uiPlay.load());
        return juce::JSON::toString(juce::var(o), true);
    }
    int editorW = 1240, editorH = 780;

    void setPattern(const juce::String& json)
    {
        { const juce::ScopedLock sl(stateLock); patternJson = json; }
        auto v = juce::JSON::parse(json);
        Pattern p;
        p.bpm = v["bpm"]; p.len = juce::jmax(1.0, (double) v["len"]);
        p.sync = v["sync"]; p.multi = v["multi"]; p.punch = (float) v["punch"]; p.hum = (float) v["hum"];
        for (int i = 0; i < kTracks; ++i)
        {
            auto t = v["t"][i];
            p.tracks[i].gain = (float) t["g"]; p.tracks[i].tune = (float) t["u"]; p.tracks[i].pan = (float) t["p"];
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
        { const juce::ScopedLock sl(stateLock); sampleData[track] = base64; sampleRates[track] = rate; }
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

    // número estable entre 0 y 1: el mismo golpe en la misma vuelta siempre da el mismo desfase
    static double noise(int track, int index, long long cycle)
    {
        auto x = (uint32_t) (track * 73856093u) ^ (uint32_t) (index * 19349663u) ^ (uint32_t) (cycle * 83492791LL);
        x ^= x >> 13; x *= 0x5bd1e995u; x ^= x >> 15;
        return (x & 0xffffff) / 16777216.0;
    }

    void processBlock(juce::AudioBuffer<float>& out, juce::MidiBuffer& midi) override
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

        // controlador MIDI: notas 36-51 = los 16 sonidos; 60-84 = 808 afinado (72 = tono original)
        for (const auto item : midi)
        {
            const auto m = item.getMessage();
            if (! m.isNoteOn()) continue;
            const int note = m.getNoteNumber();
            int t = -1; float semi = 0;
            if (note >= 36 && note < 36 + kTracks) t = note - 36;
            else if (note >= 60 && note <= 84) { t = 4; semi = (float) (note - 72); }
            if (t >= 0 && triggers.size() < triggers.capacity())
                triggers.push_back({ juce::jlimit(0, num - 1, item.samplePosition), t, m.getFloatVelocity(),
                                     semi + pattern.tracks[t].tune });
        }
        midi.clear();

        if (hostPlaying || uiPlay)
        {
            const double a = juce::jmax(0.0, hostPlaying ? ppq * 4.0 : clock);
            const double b = a + num * inc;
            const double maxLate = pattern.hum * 0.012 * bpm * 4.0 / 60.0;   // hasta 12 ms
            clock = b;
            step = (int) std::fmod(a, len);
            // hasta aquí solo están los golpes de los pads: se graban ajustados a 1/16
            if (recording)
                for (const auto& tr : triggers)
                    if (recorded.size() < recorded.capacity())
                        recorded.push_back({ tr.track, (int) (std::llround(a + tr.offset * inc) % (long long) len),
                                             tr.vel, tr.semi - pattern.tracks[tr.track].tune });
            for (int t = 0; t < kTracks; ++t)
            {
                const auto& events = pattern.tracks[t].events;
                for (int index = 0; index < (int) events.size(); ++index)
                {
                    const auto& e = events[(size_t) index];
                    const auto first = (long long) std::floor((a - e.pos - maxLate) / len);
                    for (auto cycle = juce::jmax(0LL, first); cycle <= first + 2; ++cycle)
                    {
                        const double when = e.pos + cycle * len + noise(t, index, cycle) * maxLate;
                        if (when < a - 1.0e-9 || when >= b - 1.0e-9) continue;
                        const float softer = 1.0f - (float) noise(t + 31, index, cycle) * 0.3f * pattern.hum;
                        if (triggers.size() < triggers.capacity())
                            triggers.push_back({ juce::jlimit(0, num - 1, (int) ((when - a) / inc)), t, e.vel * softer, e.semi });
                    }
                }
            }
        }
        else { clock = 0; step = -1; }
        std::sort(triggers.begin(), triggers.end(),
                  [](const Trigger& x, const Trigger& y) { return x.offset < y.offset; });

        // destino de cada pista: su propia salida o la mezcla principal
        float* dest[kTracks][2];
        for (int t = 0; t < kTracks; ++t)
        {
            int bus = 0;
            if (pattern.multi && ! standalone && t + 1 < getBusCount(false) && getBus(false, t + 1)->isEnabled())
                bus = t + 1;
            auto target = getBusBuffer(out, false, bus);
            dest[t][0] = target.getWritePointer(0);
            dest[t][1] = target.getWritePointer(1);
        }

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
                for (int c = 0; c < 2; ++c)
                {
                    float x = data.getSample(c, i) * (1.0f - frac) + data.getSample(c, i + 1) * frac;
                    x *= v.vel * pattern.tracks[t].gain;
                    if (t == 4) x = std::tanh(k * x) / std::tanh(k);
                    dest[t][c][n] += x * (c == 0 ? juce::jmin(1.0f, 1.0f - pan) : juce::jmin(1.0f, 1.0f + pan));
                }
                v.pos += v.inc;
            }
        }
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "DJ JHOON RITMOS TB"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 2.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock& dest) override
    {
        const juce::ScopedLock sl(stateLock);
        juce::MemoryOutputStream out(dest, false);
        out.writeString(uiState); out.writeString(patternJson);
        for (int i = 0; i < kTracks; ++i) { out.writeDouble(sampleRates[i]); out.writeString(sampleData[i]); }
    }
    void setStateInformation(const void* data, int size) override
    {
        juce::MemoryInputStream in(data, (size_t) size, false);
        const auto ui = in.readString(), pat = in.readString();
        if (ui.isEmpty()) return;
        { const juce::ScopedLock sl(stateLock); uiState = ui; }
        if (pat.isNotEmpty()) setPattern(pat);
        for (int i = 0; i < kTracks; ++i)
        {
            const double rate = in.readDouble();
            setSample(i, rate, in.readString());
        }
    }

private:
    juce::SpinLock lock;
    Pattern pattern;
    std::unique_ptr<Sample> samples[kTracks];
    Voice voices[kTracks];
    std::vector<Trigger> triggers;
    std::vector<Hit> recorded;
    double sampleRate = 44100, clock = 0;
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit Editor(Processor& p) : AudioProcessorEditor(p), proc(p), web(options())
    {
        // leer antes: setResizeLimits llama a resized() y pisaría el tamaño guardado
        const int w = proc.editorW, h = proc.editorH;
        addAndMakeVisible(web);
        setResizable(true, true);
        setResizeLimits(700, 450, 2600, 1700);
        setSize(w, h);
        web.goToURL(juce::WebBrowserComponent::getResourceProviderRoot());
        startTimerHz(30);
    }
    ~Editor() override
    {
        Processor::setting("tam_tb.txt").replaceWithText(juce::String(getWidth()) + " " + juce::String(getHeight()));
    }
    void resized() override
    {
        web.setBounds(getLocalBounds());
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
            .withNativeFunction("writeFile", [this](const Args& a, Done done)
            {
                const auto kind = a[0].toString();
                auto file = Processor::exportDir(kind);
                auto parts = juce::StringArray::fromTokens(a[1].toString(), "/", "");
                for (auto& part : parts)
                    file = file.getChildFile(juce::File::createLegalFileName(part));
                file.getParentDirectory().createDirectory();
                if (file.existsAsFile()) file = file.getNonexistentSibling();
                juce::MemoryOutputStream bytes;
                const bool ok = juce::Base64::convertFromBase64(bytes, a[2].toString())
                                && file.replaceWithData(bytes.getData(), bytes.getDataSize());
                const juce::String msg = (ok ? "Guardado: " : "No se pudo guardar: ") + file.getFullPathName();
                web.evaluateJavascript("say(" + juce::JSON::toString(juce::var(msg)) + ")");
                done({});
            })
            .withNativeFunction("chooseExport", [this](const Args& a, Done done)
            {
                const auto kind = a[0].toString();
                chooser = std::make_unique<juce::FileChooser>("Carpeta para exportar " + kind, Processor::exportDir(kind));
                chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                    [this, kind](const juce::FileChooser& fc)
                    {
                        const auto dir = fc.getResult();
                        if (! dir.isDirectory()) return;
                        Processor::setting("export_" + kind + ".txt").replaceWithText(dir.getFullPathName());
                        web.evaluateJavascript("showPaths()");
                    });
                done({});
            })
            .withNativeFunction("savePreset", [this](const Args& a, Done done)
            {
                const auto name = juce::File::createLegalFileName(a[0].toString().trim());
                const auto dir = Processor::setting("presets");
                dir.createDirectory();
                const bool ok = name.isNotEmpty() && dir.getChildFile(name + ".json").replaceWithText(a[1].toString());
                const juce::String msg = (ok ? "Preset guardado: " : "No se pudo guardar el preset: ") + name;
                web.evaluateJavascript("showPresets();say(" + juce::JSON::toString(juce::var(msg)) + ")");
                done({});
            })
            .withNativeFunction("deletePreset", [this](const Args& a, Done done)
            {
                const auto list = Processor::presetFiles();
                const int i = (int) a[0];
                if (juce::isPositiveAndBelow(i, list.size())) list[i].moveToTrash();
                web.evaluateJavascript("showPresets()");
                done({});
            })
            .withNativeFunction("record", [this](const Args& a, Done done) { proc.recording = (bool) a[0]; done({}); })
            .withNativeFunction("dragAudio", [this](const Args& a, Done done)
            {
                // modo 0 = mezcla, 1 = stems, 2 = una pista
                const int mode = a[0], only = a[1];
                const auto base = juce::File::createLegalFileName(a[3].toString());
                auto tracks = proc.renderTracks(juce::jlimit(1, 8, (int) a[2]));
                int total = 0; float peak = 0;
                for (auto& b : tracks) total = juce::jmax(total, b.getNumSamples());
                juce::AudioBuffer<float> mix(2, total);
                mix.clear();
                for (auto& b : tracks)
                    for (int c = 0; c < b.getNumChannels() && b.getNumSamples() > 0; ++c)
                        mix.addFrom(c, 0, b, c, 0, b.getNumSamples());
                if (total > 0) peak = mix.getMagnitude(0, total);
                const float gain = peak > 0.98f ? 0.98f / peak : 1.0f;
                juce::StringArray files;
                const char* names[] = { "KICK", "SNARE", "HIHAT", "OPENHAT", "808", "PERC", "RIM", "SHAKER", "PERC2", "PERC3", "CLAP", "TOM", "CONGA", "CRASH", "RIDE", "COWBELL" };
                auto write = [&](juce::AudioBuffer<float>& b, const juce::String& kind, const juce::String& name)
                {
                    if (b.getNumSamples() == 0) return;
                    b.applyGain(gain);
                    auto file = Processor::exportDir(kind).getChildFile(name).getNonexistentSibling();
                    if (proc.writeWav(file, b)) files.add(file.getFullPathName());
                };
                if (mode == 0 && peak > 0) write(mix, "WAV", base + "_MIX.wav");
                for (int t = 0; t < kTracks; ++t)
                    if (mode == 1 || (mode == 2 && t == only))
                        write(tracks[(size_t) t], "Stems", base + "_" + juce::String(t + 1).paddedLeft('0', 2) + "_" + names[t] + ".wav");
                if (files.isEmpty()) web.evaluateJavascript("say('No hay audio para arrastrar: revisa sample y notas.')");
                else juce::DragAndDropContainer::performExternalDragDropOfFiles(files, false, this);
                done({});
            })
            .withNativeFunction("addMidi", [this](const Args& a, Done done)
            {
                const bool folder = a[0];
                chooser = std::make_unique<juce::FileChooser>(folder ? "Carpeta de MIDIs" : "Archivos MIDI",
                                                              juce::File(), folder ? "" : "*.mid;*.midi");
                const int flags = juce::FileBrowserComponent::openMode
                    | (folder ? juce::FileBrowserComponent::canSelectDirectories
                              : juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::canSelectMultipleItems);
                chooser->launchAsync(flags, [this](const juce::FileChooser& fc)
                {
                    if (fc.getResults().isEmpty()) return;
                    juce::StringArray paths;
                    paths.addLines(Processor::setting("midi_tb.txt").loadFileAsString());
                    for (auto& f : fc.getResults()) paths.addIfNotAlreadyThere(f.getFullPathName());
                    paths.removeEmptyStrings();
                    Processor::setting("midi_tb.txt").replaceWithText(paths.joinIntoString("\n"));
                    web.evaluateJavascript("loadMidiList(true)");
                });
                done({});
            })
            .withNativeFunction("clearMidi", [this](const Args&, Done done)
            {
                Processor::setting("midi_tb.txt").deleteFile();
                web.evaluateJavascript("loadMidiList(true)");
                done({});
            })
            .withNativeFunction("save", [this](const Args& a, Done done) { { const juce::ScopedLock sl(proc.stateLock); proc.uiState = a[0].toString(); } done({}); })
            .withNativeFunction("resize", [this](const Args& a, Done done)
            {
                setSize(juce::jlimit(700, 2600, (int) a[0]), juce::jlimit(450, 1700, (int) a[1])); done({});
            })
            .withNativeFunction("addFolder", [this](const Args&, Done done)
            {
                chooser = std::make_unique<juce::FileChooser>("Elige una carpeta de samples");
                chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                    [this](const juce::FileChooser& fc)
                    {
                        const auto dir = fc.getResult();
                        if (! dir.isDirectory()) return;
                        auto list = Processor::folders();
                        list.addIfNotAlreadyThere(dir.getFullPathName());
                        Processor::saveFolders(list);
                        web.evaluateJavascript("loadFolders(" + juce::String(list.indexOf(dir.getFullPathName())) + ",true)");
                    });
                done({});
            })
            .withNativeFunction("removeFolder", [this](const Args& a, Done done)
            {
                auto list = Processor::folders();
                list.remove((int) a[0]);
                Processor::saveFolders(list);
                web.evaluateJavascript("loadFolders(0)");
                done({});
            })
            .withResourceProvider([this](const juce::String& url) -> std::optional<Web::Resource>
            {
                auto reply = [](const void* data, size_t size, const char* type)
                {
                    auto* d = static_cast<const std::byte*>(data);
                    return Web::Resource { { d, d + size }, type };
                };
                auto text = [&reply](const juce::String& t) { return reply(t.toRawUTF8(), t.getNumBytesAsUTF8(), "application/json"); };
                if (url == "/midi.json")
                {
                    midis = Processor::midiGroups();
                    juce::Array<juce::var> out;
                    for (auto& g : midis)
                    {
                        juce::Array<juce::var> names;
                        for (auto& f : g.second) names.add(f.getFileName());
                        auto* o = new juce::DynamicObject();
                        o->setProperty("name", g.first); o->setProperty("files", names);
                        out.add(juce::var(o));
                    }
                    return text(juce::JSON::toString(juce::var(out), true));
                }
                if (url.startsWith("/midi/"))
                {
                    const auto parts = juce::StringArray::fromTokens(url.substring(6), "/", "");
                    const int i = parts[0].getIntValue(), j = parts[1].getIntValue();
                    juce::MemoryBlock bytes;
                    if (juce::isPositiveAndBelow(i, (int) midis.size()) && juce::isPositiveAndBelow(j, midis[(size_t) i].second.size())
                        && midis[(size_t) i].second[j].loadFileAsData(bytes))
                        return reply(bytes.getData(), bytes.getSize(), "application/octet-stream");
                    return std::nullopt;
                }
                if (url == "/presets.json")
                {
                    juce::Array<juce::var> names;
                    for (auto& f : Processor::presetFiles()) names.add(f.getFileNameWithoutExtension());
                    return text(juce::JSON::toString(juce::var(names), true));
                }
                if (url.startsWith("/preset/"))
                {
                    const auto list = Processor::presetFiles();
                    const int i = url.substring(8).getIntValue();
                    if (juce::isPositiveAndBelow(i, list.size())) return text(list[i].loadFileAsString());
                    return std::nullopt;
                }
                if (url == "/paths.json")
                {
                    auto* o = new juce::DynamicObject();
                    for (auto* kind : { "MIDI", "Stems", "WAV" })
                        o->setProperty(kind, Processor::exportDir(kind).getFullPathName());
                    return text(juce::JSON::toString(juce::var(o), true));
                }
                if (url == "/state.json") return text(proc.stateJson());
                if (url == "/folders.json")
                {
                    juce::Array<juce::var> out;
                    files.clear();
                    for (auto& path : Processor::folders())
                    {
                        const juce::File dir(path);
                        auto found = dir.findChildFiles(juce::File::findFiles, true, "*.wav;*.mp3;*.ogg;*.flac;*.aif;*.aiff");
                        juce::Array<juce::var> names;
                        for (auto& f : found) names.add(f.getRelativePathFrom(dir).replaceCharacter('\\', '/'));
                        files.push_back(found);
                        auto* o = new juce::DynamicObject();
                        o->setProperty("name", dir.getFileName()); o->setProperty("files", names);
                        out.add(juce::var(o));
                    }
                    return text(juce::JSON::toString(juce::var(out), true));
                }
                if (url.startsWith("/file/"))
                {
                    const auto parts = juce::StringArray::fromTokens(url.substring(6), "/", "");
                    const int i = parts[0].getIntValue(), j = parts[1].getIntValue();
                    juce::MemoryBlock bytes;
                    if (juce::isPositiveAndBelow(i, (int) files.size()) && juce::isPositiveAndBelow(j, files[(size_t) i].size())
                        && files[(size_t) i][j].loadFileAsData(bytes))
                        return reply(bytes.getData(), bytes.getSize(), "application/octet-stream");
                    return std::nullopt;
                }
                return reply(BinaryData::index_html, (size_t) BinaryData::index_htmlSize, "text/html");
            });
    }
    void timerCallback() override
    {
        const int s = proc.step;
        if (s != lastStep) { lastStep = s; web.evaluateJavascript("mark(" + juce::String(s) + ")"); }
        for (const auto& r : proc.takeRecorded())
            web.evaluateJavascript("recHit(" + juce::String(r.track) + "," + juce::String(r.step) + ","
                                   + juce::String(r.vel, 3) + "," + juce::String(r.semi) + ")");
        const double h = proc.hostBpm;
        if (h > 0) web.evaluateJavascript("if(S.sync&&S.bpm!==" + juce::String(h) + ")setBpm(" + juce::String(h) + ")");
    }
    Processor& proc;
    std::vector<juce::Array<juce::File>> files;
    Processor::MidiGroups midis;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::WebBrowserComponent web;
    int lastStep = -2;
};

juce::AudioProcessorEditor* Processor::createEditor() { return new Editor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
