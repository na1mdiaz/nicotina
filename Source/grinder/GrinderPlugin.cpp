// =====================================================================================
//  PEPELUS GRINDER · plugin (VST3 / AU) · uso personal
//  Pegas un link (YouTube, SoundCloud... lo que entienda yt-dlp), el grinder lo muele:
//  baja el audio, lo guarda en Música/KUSA, saca BPM y tonalidad, lo recortas, lo escuchas
//  y lo arrastras a FL Studio. También analiza en directo lo que suena por la pista.
//
//  El "motor" (yt-dlp + deno) se descarga solo la primera vez en:
//    Windows: %APPDATA%\PEPELUS\GRINDER\bin      Mac: ~/Library/PEPELUS/GRINDER/bin
// =====================================================================================
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_gui_extra/juce_gui_extra.h>
#include <deque>
#include "GrinderUI.h"
#include "GrinderEngine.h"

#if JUCE_WINDOWS
bool grinderDecodeWithMediaFoundation (const wchar_t* path, std::vector<float>& out, int& channels, double& sampleRate, double maxSeconds);
#endif

namespace
{
    constexpr double kMaxSeconds = 12.0 * 60.0;   // lo máximo que carga de un audio (12 min)
    constexpr double kLiveSeconds = 12.0;         // ventana del análisis en directo

    juce::File baseDir()     { return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getChildFile ("PEPELUS").getChildFile ("GRINDER"); }
    juce::File binDir()      { return baseDir().getChildFile ("bin"); }
    juce::File musicDir()    { return juce::File::getSpecialLocation (juce::File::userMusicDirectory).getChildFile ("KUSA"); }
    juce::File boteDir()     { return musicDir().getChildFile ("descargas"); }   // lo que bajas (con su índice)
    juce::File cogollosDir() { return musicDir().getChildFile ("samples"); }     // los trozos que arrastras a FL

   #if JUCE_WINDOWS
    juce::File ytdlpFile() { return binDir().getChildFile ("ytdlp").getChildFile ("yt-dlp.exe"); }
    juce::File oldYtdlp()  { return binDir().getChildFile ("yt-dlp.exe"); }
    juce::File denoFile()  { return binDir().getChildFile ("deno.exe"); }
    const char* kYtdlpUrl = "https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp_win.zip";   // versión "desempaquetada": arranca al instante
    const char* kDenoUrl  = "https://github.com/denoland/deno/releases/latest/download/deno-x86_64-pc-windows-msvc.zip";
   #else
    juce::File ytdlpFile() { return binDir().getChildFile ("ytdlp").getChildFile ("yt-dlp_macos"); }
    juce::File oldYtdlp()  { return binDir().getChildFile ("yt-dlp"); }
    juce::File denoFile()  { return binDir().getChildFile ("deno"); }
    const char* kYtdlpUrl = "https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp_macos.zip";
    #if defined (__aarch64__) || defined (__arm64__)
     const char* kDenoUrl = "https://github.com/denoland/deno/releases/latest/download/deno-aarch64-apple-darwin.zip";
    #else
     const char* kDenoUrl = "https://github.com/denoland/deno/releases/latest/download/deno-x86_64-apple-darwin.zip";
    #endif
   #endif

    // el primer link que haya en un texto (sirve si copias "mira esto https://youtu.be/...")
    juce::String firstLink (const juce::String& text)
    {
        if (text.length() > 4000) return {};
        for (auto tok : juce::StringArray::fromTokens (text, " \t\r\n", "\""))
            if (tok.startsWithIgnoreCase ("http://") || tok.startsWithIgnoreCase ("https://")) return tok.trim();
        return {};
    }

    bool engineReady() { return ytdlpFile().getSize() > 1000000 && ytdlpFile().getSiblingFile ("_internal").isDirectory() && denoFile().getSize() > 1000000; }

    juce::var obj (std::initializer_list<std::pair<const char*, juce::var>> kv)
    {
        auto* o = new juce::DynamicObject();
        for (auto& p : kv) o->setProperty (p.first, p.second);
        return juce::var (o);
    }

    // saca el id de un link de YouTube (para saber si ya está en el bote sin preguntar a internet)
    juce::String youtubeId (juce::String u)
    {
        u = u.trim();
        auto take = [] (const juce::String& s)
        {
            juce::String id;
            for (auto c : s) { if (juce::CharacterFunctions::isLetterOrDigit (c) || c == '-' || c == '_') id << juce::String::charToString (c); else break; }
            return id.length() == 11 ? id : juce::String();
        };
        if (u.containsIgnoreCase ("youtu.be/")) return take (u.fromFirstOccurrenceOf ("youtu.be/", false, true));
        for (auto key : { "/shorts/", "/live/", "/embed/" })
            if (u.containsIgnoreCase (key)) return take (u.fromFirstOccurrenceOf (key, false, true));
        if (u.containsIgnoreCase ("youtube.com") && u.contains ("v=")) return take (u.fromFirstOccurrenceOf ("v=", false, false));
        return {};
    }

    juce::AudioBuffer<float> resampleTo (const juce::AudioBuffer<float>& in, double fromSr, double toSr)
    {
        if (fromSr <= 0 || toSr <= 0 || std::abs (fromSr - toSr) < 0.5) return in;
        const double ratio = fromSr / toSr;
        const int outN = juce::jmax (1, (int) std::floor (in.getNumSamples() / ratio) - 4);
        juce::AudioBuffer<float> out (2, outN);
        for (int c = 0; c < 2; ++c)
        {
            juce::LagrangeInterpolator li;
            li.process (ratio, in.getReadPointer (juce::jmin (c, in.getNumChannels() - 1)), out.getWritePointer (c), outN);
        }
        return out;
    }

    // ------------------------------------------------ hilo de trabajos (descargas, análisis...)
    class JobThread : public juce::Thread
    {
    public:
        explicit JobThread (const juce::String& name) : juce::Thread (name) {}
        ~JobThread() override { stop(); }
        void add (std::function<void()> f)
        {
            { const juce::ScopedLock sl (lock); jobs.push_back (std::move (f)); }
            if (! isThreadRunning()) startThread(); else ev.signal();
        }
        bool busy() const { return working.load(); }
        void stop() { signalThreadShouldExit(); ev.signal(); stopThread (8000); }
    private:
        void run() override
        {
            while (! threadShouldExit())
            {
                std::function<void()> f;
                { const juce::ScopedLock sl (lock); if (! jobs.empty()) { f = std::move (jobs.front()); jobs.pop_front(); } }
                if (f) { working = true; f(); working = false; }
                else ev.wait (500);
            }
        }
        juce::CriticalSection lock;
        std::deque<std::function<void()>> jobs;
        juce::WaitableEvent ev;
        std::atomic<bool> working { false };
    };
}

// ================================================================ procesador
class GrinderProcessor : public juce::AudioProcessor
{
public:
    GrinderProcessor()
        : AudioProcessor (BusesProperties().withInput ("Input", juce::AudioChannelSet::stereo(), true)
                                           .withOutput ("Output", juce::AudioChannelSet::stereo(), true))
    {
        formats.registerBasicFormats();
        loadIndex();
    }
    ~GrinderProcessor() override
    {
        killTool();
        worker.stop();
        liveWorker.stop();
    }

    const juce::String getName() const override { return "PEPELUS GRINDER"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return "PEPELUS GRINDER"; }
    void changeProgramName (int, const juce::String&) override {}
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        const auto out = l.getMainOutputChannelSet(), in = l.getMainInputChannelSet();
        if (out != juce::AudioChannelSet::stereo() && out != juce::AudioChannelSet::mono()) return false;
        return in == juce::AudioChannelSet::stereo() || in == juce::AudioChannelSet::mono();
    }

    void prepareToPlay (double sampleRate, int) override
    {
        hostSr = sampleRate > 0 ? sampleRate : 48000.0;
        const juce::SpinLock::ScopedLockType sl (ringLock);
        ring.assign ((size_t) (hostSr * kLiveSeconds), 0.f);
        ringPos = 0;
    }
    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals nd;
        const int N = buffer.getNumSamples(); if (N <= 0) return;
        const int inCh = getTotalNumInputChannels(), outCh = getTotalNumOutputChannels();
        for (int c = inCh; c < outCh; ++c) buffer.clear (c, 0, N);
        if (inCh == 1 && outCh > 1) buffer.copyFrom (1, 0, buffer, 0, 0, N);

        const float* L = buffer.getReadPointer (0);
        const float* R = buffer.getReadPointer (outCh > 1 ? 1 : 0);
        float pk = 0.f; for (int i = 0; i < N; ++i) pk = juce::jmax (pk, std::abs (L[i]), std::abs (R[i]));
        inPeak.store (juce::jmax (pk, inPeak.load() * 0.9f));

        // análisis en directo: guardar lo que suena (en mono) en un anillo de 12 s
        if (liveOn.load())
        {
            const juce::SpinLock::ScopedTryLockType tl (ringLock);
            if (tl.isLocked() && ! ring.empty())
            {
                const size_t cap = ring.size();
                for (int i = 0; i < N; ++i) { ring[ringPos] = 0.5f * (L[i] + R[i]); if (++ringPos >= cap) ringPos = 0; }
            }
        }

        // escuchar el sample por la salida, encima de lo que pasa por la pista
        if (playing.load())
        {
            const juce::SpinLock::ScopedTryLockType tl (prevLock);
            if (tl.isLocked())
            {
                if (prev == nullptr) playing.store (false);
                else
                {
                    const int len = prev->getNumSamples(); int p = playPos;
                    const bool lp = looping.load();
                    for (int i = 0; i < N; ++i)
                    {
                        if (p >= len) { if (lp && len > 0) p = 0; else break; }
                        for (int c = 0; c < juce::jmin (2, outCh); ++c) buffer.addSample (c, i, prev->getSample (c, p));
                        ++p;
                    }
                    playPos = p; playFrac.store (len > 0 ? (float) p / (float) len : 0.f);
                    if (p >= len && ! lp) playing.store (false);
                }
            }
        }
        // red de seguridad: nunca un pitido en el DAW
        for (int c = 0; c < outCh; ++c)
        {
            auto* d = buffer.getWritePointer (c);
            for (int i = 0; i < N; ++i) if (! std::isfinite (d[i])) { buffer.clear(); return; }
        }
    }

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        juce::ValueTree t ("PEPELUSGRINDER"); t.setProperty ("json", stateJson, nullptr);
        if (auto xml = t.createXml()) copyXmlToBinary (*xml, dest);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size)) { auto t = juce::ValueTree::fromXml (*xml); if (t.isValid()) { stateJson = t["json"].toString(); stateDirty = true; } }
    }

    // ------------------------------------------------ mensajes hacia la interfaz (desde cualquier hilo)
    void post (const juce::String& name, const juce::var& v)
    {
        const juce::ScopedLock sl (outLock);
        outbox.push_back ({ name, v });
        if (outbox.size() > 200) outbox.pop_front();
    }
    std::vector<std::pair<juce::String, juce::var>> drain()
    {
        const juce::ScopedLock sl (outLock);
        std::vector<std::pair<juce::String, juce::var>> v (outbox.begin(), outbox.end());
        outbox.clear();
        return v;
    }
    void toast (const juce::String& s) { post ("toast", s); }
    juce::var getCurrentTrack() { const juce::ScopedLock sl (outLock); return currentTrack; }
    void status (const juce::String& phase, double pct, const juce::String& text)
    {
        post ("busy", obj ({ { "phase", phase }, { "pct", pct }, { "text", text } }));
    }

    // ------------------------------------------------ el motor (yt-dlp + deno)
    void installEngine()
    {
        worker.add ([this]
        {
            if (! doInstall()) { status ("idle", 0, {}); return; }
            status ("idle", 0, {});
            post ("engine", obj ({ { "ready", true } }));
            toast ("MOTOR LISTO 🌿 YA PUEDES DESCARGAR");
        });
    }
    void updateEngine()
    {
        worker.add ([this]
        {
            const bool ok = installYtdlp ("ACTUALIZANDO EL MOTOR") && doInstall();
            status ("idle", 0, {});
            toast (ok ? "MOTOR ACTUALIZADO 🌿" : "NO SE PUDO ACTUALIZAR: MIRA TU INTERNET");
        });
    }

    // ------------------------------------------------ moler un link
    void grind (const juce::String& rawUrl)
    {
        const auto url = rawUrl.trim();
        if (! url.startsWithIgnoreCase ("http")) { toast ("ESO NO PARECE UN LINK"); return; }
        if (worker.busy()) { toast ("ESPERA, AÚN ESTÁ DESCARGANDO"); return; }
        worker.add ([this, url]
        {
            // ¿ya estaba en el bote?
            const auto id = youtubeId (url);
            if (id.isNotEmpty())
            {
                auto e = findEntry (id);
                if (e.isObject() && juce::File (e["file"].toString()).existsAsFile()) { loadTrack (e, true); return; }
            }
            if (! engineReady() && ! doInstall()) { status ("idle", 0, {}); return; }

            boteDir().createDirectory();
            status ("grind", -1, "CONECTANDO CON YOUTUBE…");
            juce::String doneLine, lastErr;
            const auto t0 = juce::Time::getMillisecondCounterHiRes();
            juce::String log; int lastLoggedPct = -10;
            auto note = [&] (const juce::String& l) { log << juce::String ((juce::Time::getMillisecondCounterHiRes() - t0) / 1000.0, 1) << "s  " << l << "\n"; };
            note ("link: " + url);
            const juce::StringArray args {
                ytdlpFile().getFullPathName(),
                "--no-playlist", "--no-mtime", "--encoding", "utf-8", "--concurrent-fragments", "4",
                "--js-runtimes", "deno:" + denoFile().getFullPathName(),
                "-f", "bestaudio[ext=m4a]/bestaudio[acodec^=mp4a]/bestaudio/best",
                "-o", boteDir().getFullPathName() + juce::File::getSeparatorString() + "%(extractor)s-%(id)s.%(ext)s",
                "--newline", "--progress", "--progress-template", "download:[GRIND]%(progress._percent_str)s|%(progress._speed_str)s",
                "--print", "after_move:[DONE]%(id)s|%(duration)s|%(filepath)s|%(title)s",
                url };
            const int code = runTool (args, [&] (const juce::String& line)
            {
                if (line.contains ("[GRIND]"))
                {
                    const auto body = line.fromFirstOccurrenceOf ("[GRIND]", false, false);
                    const auto pct = body.upToFirstOccurrenceOf ("|", false, false).retainCharacters ("0123456789.").getDoubleValue();
                    const auto speed = body.fromFirstOccurrenceOf ("|", false, false).trim().replace ("MiB/s", " MB/s").replace ("KiB/s", " KB/s");
                    status ("grind", juce::jlimit (0.0, 100.0, pct), "DESCARGANDO " + juce::String ((int) pct) + "%" + (speed.containsAnyOf ("0123456789") ? " · " + speed : juce::String()));
                    if ((int) pct >= lastLoggedPct + 10) { lastLoggedPct = (int) pct; note (body); }
                }
                else
                {
                    if (line.contains ("[DONE]")) doneLine = line.fromFirstOccurrenceOf ("[DONE]", false, false);
                    else if (line.startsWith ("ERROR")) lastErr = line;
                    if (line.trim().isNotEmpty()) note (line.trim());
                    if (line.contains ("[youtube]") && line.containsIgnoreCase ("Downloading")) status ("grind", -1, "PREPARANDO…");
                }
            }, 15 * 60 * 1000);

            note ("fin (código " + juce::String (code) + ")");
            musicDir().createDirectory();
            musicDir().getChildFile ("registro.txt").replaceWithText (log);
            if (code != 0 || doneLine.isEmpty())
            {
                status ("idle", 0, {});
                if (code == -998) return;   // cerrado
                toast (explainError (lastErr));
                return;
            }
            // id|duración|ruta|título
            const auto vid = doneLine.upToFirstOccurrenceOf ("|", false, false);
            auto rest = doneLine.fromFirstOccurrenceOf ("|", false, false);
            const auto dur = rest.upToFirstOccurrenceOf ("|", false, false).getDoubleValue();
            rest = rest.fromFirstOccurrenceOf ("|", false, false);
            const auto path = rest.upToFirstOccurrenceOf ("|", false, false);
            const auto title = rest.fromFirstOccurrenceOf ("|", false, false).trim();

            auto* o = new juce::DynamicObject();
            o->setProperty ("id", vid.isNotEmpty() ? vid : juce::String (juce::Time::currentTimeMillis()));
            o->setProperty ("title", title.isNotEmpty() ? title : juce::File (path).getFileNameWithoutExtension());
            o->setProperty ("file", path);
            o->setProperty ("dur", dur);
            o->setProperty ("url", url);
            o->setProperty ("added", juce::Time::currentTimeMillis());
            loadTrack (juce::var (o), false);
        });
    }

    void loadById (const juce::String& id)
    {
        auto e = findEntry (id);
        if (! e.isObject()) { toast ("NO ESTÁ EN TUS DESCARGAS"); return; }
        if (! juce::File (e["file"].toString()).existsAsFile()) { toast ("ESE ARCHIVO YA NO ESTÁ EN LA CARPETA"); return; }
        worker.add ([this, e] { loadTrack (e, true); });
    }

    void openLocalFile (const juce::File& f)
    {
        worker.add ([this, f]
        {
            auto* o = new juce::DynamicObject();
            o->setProperty ("id", "local-" + juce::String::toHexString (f.getFullPathName().hashCode64()));
            o->setProperty ("title", f.getFileNameWithoutExtension());
            o->setProperty ("file", f.getFullPathName());
            o->setProperty ("added", juce::Time::currentTimeMillis());
            loadTrack (juce::var (o), false);
        });
    }

    // ------------------------------------------------ el sample: render, escucha, exportar
    bool renderNow (const juce::var& v, juce::AudioBuffer<float>& out, double& sr)
    {
        std::shared_ptr<juce::AudioBuffer<float>> s;
        { const juce::ScopedLock sl (srcLock); s = src; sr = srcSr; }
        if (s == nullptr || s->getNumSamples() < 2) return false;
        grinder::EditParams p;
        p.start = (double) v.getProperty ("start", 0.0); p.end = (double) v.getProperty ("end", 1.0);
        p.semis = (double) v.getProperty ("semis", 0.0); p.gainDb = (double) v.getProperty ("gain", 0.0);
        p.reverse = (bool) v.getProperty ("reverse", false); p.fadeIn = (bool) v.getProperty ("fadeIn", false);
        p.fadeOut = (bool) v.getProperty ("fadeOut", false); p.normalize = (bool) v.getProperty ("normalize", false);
        std::vector<float> l, r;
        grinder::render ({ s->getReadPointer (0), s->getReadPointer (juce::jmin (1, s->getNumChannels() - 1)) }, s->getNumSamples(), p, l, r);
        if (l.empty()) return false;
        out.setSize (2, (int) l.size());
        out.copyFrom (0, 0, l.data(), (int) l.size());
        out.copyFrom (1, 0, r.data(), (int) r.size());
        return true;
    }
    void play (const juce::var& v)
    {
        juce::AudioBuffer<float> b; double sr = 0;
        if (! renderNow (v, b, sr)) { toast ("PRIMERO DESCARGA ALGO"); return; }
        auto nb = std::make_unique<juce::AudioBuffer<float>> (resampleTo (b, sr, hostSr));
        nb->applyGain (0.9f);
        looping.store ((bool) v.getProperty ("loop", false));
        const juce::SpinLock::ScopedLockType sl (prevLock);
        prev = std::move (nb); playPos = 0; playFrac.store (0.f); playing.store (true);
    }
    void stop() { playing.store (false); }
    void setLoop (bool b) { looping.store (b); }

    // cada exportación crea un archivo nuevo: los clips que ya están en el DAW no cambian nunca
    juce::File exportClip (const juce::var& v)
    {
        juce::AudioBuffer<float> b; double sr = 0;
        if (! renderNow (v, b, sr)) { toast ("PRIMERO DESCARGA ALGO"); return {}; }
        cogollosDir().createDirectory();
        auto name = juce::File::createLegalFileName (v.getProperty ("name", "sample").toString()).substring (0, 90).trim();
        if (name.isEmpty()) name = "sample";
        auto f = cogollosDir().getChildFile (name + ".wav").getNonexistentSibling (true);
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::OutputStream> os (std::make_unique<juce::FileOutputStream> (f));
        auto opts = juce::AudioFormatWriterOptions{}.withSampleRate (sr).withNumChannels (2).withBitsPerSample (24);
        if (auto w = wav.createWriterFor (os, opts))
        {
            w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
            w.reset();
            return f;
        }
        toast ("NO PUEDO GUARDAR EL SAMPLE");
        return {};
    }

    // ------------------------------------------------ análisis en directo (lo que suena por la pista)
    void liveTick()
    {
        if (! liveOn.load() || liveWorker.busy()) return;
        std::vector<float> lin;
        {
            const juce::SpinLock::ScopedLockType sl (ringLock);
            lin.resize (ring.size());
            const size_t cap = ring.size();
            for (size_t i = 0; i < cap; ++i) lin[i] = ring[(ringPos + i) % cap];
        }
        const double sr = hostSr;
        liveWorker.add ([this, lin = std::move (lin), sr]
        {
            double e = 0; for (auto x : lin) e += x * x;
            const double rms = lin.empty() ? 0 : std::sqrt (e / (double) lin.size());
            if (rms < 0.003) { post ("live", obj ({ { "silent", true } })); return; }
            const auto a = grinder::analyse ({ lin.data() }, (int) lin.size(), sr);
            post ("live", analysisVar (a));
        });
    }

    // ------------------------------------------------ biblioteca (el bote)
    juce::var libraryList()
    {
        const juce::ScopedLock sl (indexLock);
        juce::Array<juce::var> items;
        if (auto* a = index.getArray())
            for (auto& e : *a)
            {
                auto c = e.clone();
                if (auto* o = c.getDynamicObject()) o->setProperty ("exists", juce::File (e["file"].toString()).existsAsFile());
                items.add (c);
            }
        std::sort (items.begin(), items.end(), [] (const juce::var& x, const juce::var& y) { return (juce::int64) x["added"] > (juce::int64) y["added"]; });
        return items;
    }
    void forget (const juce::String& id)
    {
        {
            const juce::ScopedLock sl (indexLock);
            if (auto* a = index.getArray())
                for (int i = a->size(); --i >= 0;)
                    if ((*a)[i]["id"].toString() == id)
                    {
                        juce::File ((*a)[i]["file"].toString()).moveToTrash();
                        a->remove (i);
                    }
        }
        saveIndex();
        post ("lib", libraryList());
    }

    juce::AudioFormatManager formats;
    std::atomic<bool> playing { false }, looping { false }, liveOn { false };
    std::atomic<float> inPeak { 0.f }, playFrac { 0.f };
    double hostSr = 48000.0;
    juce::String stateJson; bool stateDirty = false;
    juce::var currentTrack;   // lo último cargado (para cuando se reabre la ventana)
    JobThread worker { "grinder" }, liveWorker { "grinder-live" };

private:
    static juce::var analysisVar (const grinder::Analysis& a)
    {
        return obj ({ { "bpm", a.bpm }, { "bpmConf", a.bpmConf }, { "keyPc", a.keyPc }, { "minor", a.minor }, { "keyConf", a.keyConf },
                      { "key", juce::String (grinder::keyName (a.keyPc, a.minor)) }, { "camelot", juce::String (grinder::camelot (a.keyPc, a.minor)) },
                      { "relative", juce::String (grinder::relativeKey (a.keyPc, a.minor)) } });
    }

    static juce::String explainError (const juce::String& e)
    {
        if (e.isEmpty()) return "NO SE PUDO DESCARGAR ESE LINK · DALE A ⟳ ACTUALIZAR MOTOR";
        if (e.containsIgnoreCase ("Sign in") || e.containsIgnoreCase ("bot")) return "YOUTUBE SE PONE TONTO CON ESE VÍDEO: PRUEBA OTRO O ACTUALIZA EL MOTOR";
        if (e.containsIgnoreCase ("unavailable") || e.containsIgnoreCase ("private")) return "ESE VÍDEO NO ESTÁ DISPONIBLE (PRIVADO O BORRADO)";
        if (e.containsIgnoreCase ("Unsupported URL")) return "ESE LINK NO SE PUEDE DESCARGAR";
        if (e.containsIgnoreCase ("age")) return "ESE VÍDEO TIENE RESTRICCIÓN DE EDAD";
        if (e.containsIgnoreCase ("network") || e.containsIgnoreCase ("resolve") || e.containsIgnoreCase ("timed out")) return "SIN CONEXIÓN: MIRA TU INTERNET";
        return "ERROR: " + e.fromFirstOccurrenceOf ("ERROR:", false, false).trim().toUpperCase().substring (0, 110);
    }

    // descarga un archivo de internet con barra de progreso
    bool fetch (const char* url, const juce::File& dest, const juce::String& label)
    {
        auto tmp = dest.getSiblingFile (dest.getFileName() + ".part");
        tmp.deleteFile();
        auto opts = juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress).withConnectionTimeoutMs (20000).withNumRedirectsToFollow (10);
        std::unique_ptr<juce::InputStream> in (juce::URL (url).createInputStream (opts));
        if (in == nullptr) return false;
        const auto total = in->getTotalLength();
        juce::int64 got = 0;
        {
            juce::FileOutputStream out (tmp);
            if (! out.openedOk()) return false;
            juce::HeapBlock<char> buf (1 << 16);
            auto last = juce::Time::getMillisecondCounter();
            for (;;)
            {
                if (worker.threadShouldExit()) return false;
                const int n = in->read (buf, 1 << 16);
                if (n <= 0) break;
                out.write (buf, (size_t) n); got += n;
                if (juce::Time::getMillisecondCounter() - last > 150)
                {
                    last = juce::Time::getMillisecondCounter();
                    const double pct = total > 0 ? 100.0 * (double) got / (double) total : -1.0;
                    status ("install", pct, label + " " + juce::String ((double) got / 1048576.0, 1) + " MB");
                }
            }
            out.flush();
        }
        if (got < 100000 || (total > 0 && got < total)) { tmp.deleteFile(); return false; }
        dest.deleteFile();
        return tmp.moveFileTo (dest);
    }

    bool installYtdlp (const juce::String& label)
    {
        binDir().createDirectory();
        auto zip = binDir().getChildFile ("ytdlp.zip");
        if (! fetch (kYtdlpUrl, zip, label)) { toast ("NO PUDE BAJAR EL MOTOR (yt-dlp). MIRA TU INTERNET"); return false; }
        status ("install", -1, "DESCOMPRIMIENDO…");
        auto dir = binDir().getChildFile ("ytdlp");
        dir.deleteRecursively();
        dir.createDirectory();
        { juce::ZipFile zf (zip); zf.uncompressTo (dir, true); }
        zip.deleteFile();
        ytdlpFile().setExecutePermission (true);
        if (ytdlpFile().getSize() < 1000000) { toast ("NO PUDE DESCOMPRIMIR EL MOTOR"); return false; }
        return true;
    }

    bool doInstall()
    {
        binDir().createDirectory();
        oldYtdlp().deleteFile();   // la versión antigua (lenta al arrancar)
        if (ytdlpFile().getSize() < 1000000 || ! ytdlpFile().getSiblingFile ("_internal").isDirectory())
            if (! installYtdlp ("INSTALANDO EL MOTOR (1/2)")) return false;
        if (denoFile().getSize() < 1000000)
        {
            auto zip = binDir().getChildFile ("deno.zip");
            if (! fetch (kDenoUrl, zip, "INSTALANDO EL MOTOR (2/2)")) { toast ("NO PUDE BAJAR EL MOTOR (deno). MIRA TU INTERNET"); return false; }
            status ("install", -1, "DESCOMPRIMIENDO…");
            { juce::ZipFile zf (zip); zf.uncompressTo (binDir(), true); }
            zip.deleteFile();
            denoFile().setExecutePermission (true);
            if (denoFile().getSize() < 1000000) { toast ("NO PUDE DESCOMPRIMIR EL MOTOR"); return false; }
        }
        post ("engine", obj ({ { "ready", true } }));
        return true;
    }

    // lanza un programa y va leyendo lo que escribe, línea a línea
    int runTool (const juce::StringArray& args, std::function<void (const juce::String&)> onLine, int timeoutMs)
    {
        auto proc = std::make_shared<juce::ChildProcess>();
        if (! proc->start (args, juce::ChildProcess::wantStdOut | juce::ChildProcess::wantStdErr)) return -999;
        { const juce::ScopedLock sl (toolLock); tool = proc; }
        std::string pending;
        char buf[4096];
        const auto t0 = juce::Time::getMillisecondCounter();
        auto flushLines = [&] (bool all)
        {
            size_t s = 0;
            for (size_t i = 0; i < pending.size(); ++i)
                if (pending[i] == '\n' || pending[i] == '\r')
                {
                    if (i > s) onLine (juce::String::fromUTF8 (pending.data() + s, (int) (i - s)));
                    s = i + 1;
                }
            pending.erase (0, s);
            if (all && ! pending.empty()) { onLine (juce::String::fromUTF8 (pending.data(), (int) pending.size())); pending.clear(); }
        };
        int result = 0;
        for (;;)
        {
            if (worker.threadShouldExit()) { proc->kill(); result = -998; break; }
            const int n = proc->readProcessOutput (buf, (int) sizeof (buf));
            if (n > 0) { pending.append (buf, (size_t) n); flushLines (false); }
            else if (! proc->isRunning()) { result = (int) proc->getExitCode(); break; }
            else juce::Thread::sleep (15);
            if (juce::Time::getMillisecondCounter() - t0 > (juce::uint32) timeoutMs) { proc->kill(); result = -997; break; }
        }
        flushLines (true);
        { const juce::ScopedLock sl (toolLock); tool.reset(); }
        return result;
    }
    void killTool()
    {
        const juce::ScopedLock sl (toolLock);
        if (tool) tool->kill();
    }

    // abre el audio descargado (m4a en Windows con Media Foundation; en Mac con CoreAudio)
    bool decode (const juce::File& f, juce::AudioBuffer<float>& out, double& sr)
    {
        if (std::unique_ptr<juce::AudioFormatReader> rd { formats.createReaderFor (f) })
        {
            const int n = (int) juce::jmin<juce::int64> (rd->lengthInSamples, (juce::int64) (rd->sampleRate * kMaxSeconds));
            if (n > 0)
            {
                out.setSize (2, n); out.clear();
                rd->read (&out, 0, n, 0, true, true);
                if (rd->numChannels == 1) out.copyFrom (1, 0, out, 0, 0, n);
                sr = rd->sampleRate;
                return true;
            }
        }
       #if JUCE_WINDOWS
        std::vector<float> il; int ch = 0;
        if (grinderDecodeWithMediaFoundation (f.getFullPathName().toWideCharPointer(), il, ch, sr, kMaxSeconds) && ch > 0)
        {
            const int n = (int) (il.size() / (size_t) ch);
            out.setSize (2, n);
            for (int i = 0; i < n; ++i)
            {
                out.setSample (0, i, il[(size_t) i * (size_t) ch]);
                out.setSample (1, i, il[(size_t) i * (size_t) ch + (ch > 1 ? 1 : 0)]);
            }
            return n > 0;
        }
       #endif
        return false;
    }

    void loadTrack (juce::var entry, bool fromDisk)
    {
        const auto tLoad = juce::Time::getMillisecondCounterHiRes();
        const juce::File f (entry["file"].toString());
        musicDir().createDirectory();
        status ("analyse", -1, fromDisk ? "YA LO TENÍAS, CARGANDO…" : "SACANDO BPM Y TONO…");
        juce::AudioBuffer<float> b; double sr = 0;
        if (! decode (f, b, sr) || b.getNumSamples() < 1000)
        {
            status ("idle", 0, {});
            toast ("NO PUEDO ABRIR ESE AUDIO (" + f.getFileExtension().toUpperCase() + ")");
            return;
        }
        const auto tDecoded = juce::Time::getMillisecondCounterHiRes();
        const int n = b.getNumSamples();
        std::vector<const float*> ch { b.getReadPointer (0), b.getReadPointer (1) };
        // si ya estaba analizado, no repetir
        grinder::Analysis a;
        if (fromDisk && (double) entry.getProperty ("bpm", 0.0) > 0)
        {
            a.bpm = entry["bpm"]; a.bpmConf = entry.getProperty ("bpmConf", 0.8);
            a.keyPc = entry.getProperty ("keyPc", -1); a.minor = entry.getProperty ("minor", false); a.keyConf = entry.getProperty ("keyConf", 0.8);
        }
        else a = grinder::analyse (ch, n, sr);
        const auto pk = grinder::peaks (ch, n, 700);
        musicDir().getChildFile ("registro.txt").appendText ("abrir audio: " + juce::String ((tDecoded - tLoad) / 1000.0, 2) + "s · analizar: "
            + juce::String ((juce::Time::getMillisecondCounterHiRes() - tDecoded) / 1000.0, 2) + "s\n");

        auto meta = entry.clone();
        if (auto* o = meta.getDynamicObject())
        {
            o->setProperty ("dur", n / sr);
            o->setProperty ("bpm", a.bpm); o->setProperty ("bpmConf", a.bpmConf);
            o->setProperty ("keyPc", a.keyPc); o->setProperty ("minor", a.minor); o->setProperty ("keyConf", a.keyConf);
            if (! o->hasProperty ("added")) o->setProperty ("added", juce::Time::currentTimeMillis());
        }
        if (! entry["id"].toString().startsWith ("local-")) { putEntry (meta); saveIndex(); }

        auto shared = std::make_shared<juce::AudioBuffer<float>> (std::move (b));
        { const juce::ScopedLock sl (srcLock); src = shared; srcSr = sr; }

        auto ev = meta.clone();
        if (auto* o = ev.getDynamicObject())
        {
            auto av = analysisVar (a);
            for (auto& p : av.getDynamicObject()->getProperties()) o->setProperty (p.name, p.value);
            juce::Array<juce::var> arr; arr.ensureStorageAllocated ((int) pk.size());
            for (auto v : pk) arr.add (std::round (v * 1000.f) / 1000.0);
            o->setProperty ("peaks", arr);
            o->setProperty ("sr", sr);
            o->setProperty ("fromDisk", fromDisk);
        }
        { const juce::ScopedLock sl (outLock); currentTrack = ev; }
        status ("idle", 0, {});
        post ("track", ev);
        post ("lib", libraryList());
    }

    // ------------------------------------------------ índice del bote (index.json)
    void loadIndex()
    {
        const juce::ScopedLock sl (indexLock);
        auto f = boteDir().getChildFile ("index.json");
        index = f.existsAsFile() ? juce::JSON::parse (f) : juce::var();
        if (! index.isArray()) index = juce::Array<juce::var>();
    }
    void saveIndex()
    {
        const juce::ScopedLock sl (indexLock);
        boteDir().createDirectory();
        boteDir().getChildFile ("index.json").replaceWithText (juce::JSON::toString (index));
    }
    juce::var findEntry (const juce::String& id)
    {
        const juce::ScopedLock sl (indexLock);
        if (auto* a = index.getArray()) for (auto& e : *a) if (e["id"].toString() == id) return e.clone();
        return {};
    }
    void putEntry (const juce::var& e)
    {
        const juce::ScopedLock sl (indexLock);
        auto clean = e.clone();
        if (auto* o = clean.getDynamicObject()) { o->removeProperty ("peaks"); o->removeProperty ("exists"); }
        if (auto* a = index.getArray())
        {
            for (int i = 0; i < a->size(); ++i) if ((*a)[i]["id"].toString() == e["id"].toString()) { a->set (i, clean); return; }
            a->add (clean);
        }
    }

    juce::CriticalSection outLock, srcLock, indexLock, toolLock;
    std::deque<std::pair<juce::String, juce::var>> outbox;
    std::shared_ptr<juce::AudioBuffer<float>> src; double srcSr = 44100.0;
    std::shared_ptr<juce::ChildProcess> tool;
    juce::var index;
    juce::SpinLock prevLock, ringLock;
    std::unique_ptr<juce::AudioBuffer<float>> prev; int playPos = 0;
    std::vector<float> ring; size_t ringPos = 0;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (GrinderProcessor)
};

// ================================================================ editor (interfaz web)
class GrinderEditor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit GrinderEditor (GrinderProcessor& p) : AudioProcessorEditor (p), proc (p)
    {
        using WBC = juce::WebBrowserComponent;
        setOpaque (true);
        auto userData = baseDir().getChildFile ("webview");
        auto opts = WBC::Options {}
            .withBackend (WBC::Options::Backend::webview2)
            .withWinWebView2Options (WBC::Options::WinWebView2 {}.withUserDataFolder (userData).withStatusBarDisabled().withBackgroundColour (juce::Colour (0xff07060a)))
            .withKeepPageLoadedWhenBrowserIsHidden()
            .withNativeIntegrationEnabled()
            .withResourceProvider ([] (const juce::String& url) -> std::optional<WBC::Resource>
            {
                const auto path = url.fromLastOccurrenceOf ("/", false, false);
                if (path.isEmpty() || path == "index.html")
                {
                    WBC::Resource r; r.data.resize ((size_t) GrinderUI::index_htmlSize);
                    std::memcpy (r.data.data(), GrinderUI::index_html, (size_t) GrinderUI::index_htmlSize); r.mimeType = "text/html";
                    return r;
                }
                return std::nullopt;
            })
            .withEventListener ("ready", [this] (const juce::var&)
            {
                ready = true;
                emit ("state", obj ({ { "json", proc.stateJson } })); proc.stateDirty = false;
                emit ("engine", obj ({ { "ready", engineReady() } }));
                emit ("lib", proc.libraryList());
                auto t = proc.getCurrentTrack();
                if (t.isObject()) emit ("track", t);
            })
            .withEventListener ("state",   [this] (const juce::var& v) { proc.stateJson = v["json"].toString(); })
            .withEventListener ("grind",   [this] (const juce::var& v) { proc.grind (v["url"].toString()); })
            .withEventListener ("paste",   [this] (const juce::var& v) { emit ("pasted", obj ({ { "text", firstLink (juce::SystemClipboard::getTextFromClipboard()) }, { "andGo", (bool) v.getProperty ("andGo", false) } })); })
            .withEventListener ("copy",    [this] (const juce::var& v) { juce::SystemClipboard::copyTextToClipboard (v["text"].toString()); emit ("toast", "COPIADO 📋"); })
            .withEventListener ("install", [this] (const juce::var&)   { proc.installEngine(); })
            .withEventListener ("update",  [this] (const juce::var&)   { proc.updateEngine(); })
            .withEventListener ("load",    [this] (const juce::var& v) { proc.loadById (v["id"].toString()); })
            .withEventListener ("forget",  [this] (const juce::var& v) { proc.forget (v["id"].toString()); })
            .withEventListener ("lib",     [this] (const juce::var&)   { emit ("lib", proc.libraryList()); })
            .withEventListener ("open",    [this] (const juce::var&)   { openFile(); })
            .withEventListener ("play",    [this] (const juce::var& v) { proc.play (v); })
            .withEventListener ("stop",    [this] (const juce::var&)   { proc.stop(); })
            .withEventListener ("loop",    [this] (const juce::var& v) { proc.setLoop ((bool) v["on"]); })
            .withEventListener ("live",    [this] (const juce::var& v) { proc.liveOn.store ((bool) v["on"]); })
            .withEventListener ("reveal",  [this] (const juce::var& v)
            {
                auto d = v["what"].toString() == "bote" ? boteDir() : cogollosDir();
                d.createDirectory(); d.revealToUser();
            })
            .withEventListener ("drag", [this] (const juce::var& v)
            {
                auto f = proc.exportClip (v); if (! f.existsAsFile()) return;
                juce::DragAndDropContainer::performExternalDragDropOfFiles ({ f.getFullPathName() }, false, this);
            })
            .withEventListener ("save", [this] (const juce::var& v)
            {
                auto f = proc.exportClip (v); if (! f.existsAsFile()) return;
                f.revealToUser(); emit ("toast", "GUARDADO: " + f.getFileName());
            });
        web = std::make_unique<WBC> (opts);
        addAndMakeVisible (*web);
        setResizable (true, true);
        setResizeLimits (300, 315, 1000, 1050);
        if (auto* c = getConstrainer()) c->setFixedAspectRatio (400.0 / 420.0);
        setSize (400, 420);
        web->goToURL (WBC::getResourceProviderRoot());
        startTimerHz (20);
    }
    ~GrinderEditor() override { stopTimer(); proc.stop(); proc.liveOn.store (false); }
    void paint (juce::Graphics& g) override { g.fillAll (juce::Colour (0xff07060a)); }
    void resized() override { if (web) web->setBounds (getLocalBounds()); }

private:
    void emit (const char* name, const juce::var& v) { if (web) web->emitEventIfBrowserIsVisible (name, v); }

    void openFile()
    {
        chooser = std::make_unique<juce::FileChooser> ("Elige un audio", juce::File::getSpecialLocation (juce::File::userMusicDirectory),
                                                       proc.formats.getWildcardForAllFormats() + ";*.m4a;*.aac;*.mp4");
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [this] (const juce::FileChooser& fc)
        {
            const auto f = fc.getResult(); if (f.existsAsFile()) proc.openLocalFile (f);
        });
    }

    void timerCallback() override
    {
        if (! ready || ! web) return;
        if (proc.stateDirty) { emit ("state", obj ({ { "json", proc.stateJson } })); proc.stateDirty = false; }
        for (auto& m : proc.drain()) emit (m.first.toRawUTF8(), m.second);
        emit ("viz", obj ({ { "playing", proc.playing.load() }, { "pos", proc.playFrac.load() }, { "in", proc.inPeak.load() } }));
        if (proc.liveOn.load() && ++liveCount >= 50) { liveCount = 0; proc.liveTick(); }   // cada 2,5 s
        // copias un link en el navegador -> aparece solo en la caja (mira el portapapeles cada medio segundo)
        if (++clipCount >= 10)
        {
            clipCount = 0;
            const auto link = firstLink (juce::SystemClipboard::getTextFromClipboard());
            if (link.isNotEmpty() && link != lastClip) { lastClip = link; emit ("clip", link); }
        }
    }

    GrinderProcessor& proc;
    std::unique_ptr<juce::WebBrowserComponent> web;
    std::unique_ptr<juce::FileChooser> chooser;
    bool ready = false;
    int liveCount = 40, clipCount = 0;
    juce::String lastClip;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (GrinderEditor)
};

juce::AudioProcessorEditor* GrinderProcessor::createEditor() { return new GrinderEditor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new GrinderProcessor(); }
