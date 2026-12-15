// NivelPlugin - VST3 mono, nivelacion de volumen por secciones (clip gain).
#include <juce_audio_utils/juce_audio_utils.h>
#include "License.h"
#include "LicenseDialog.h"

#include <algorithm>
#include <array>
#include <set>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace
{
    constexpr double  kMaxCaptureSeconds = 600.0; // tope de grabacion: 10 minutos, a cualquier sample rate
    // +1 para que coincida EXACTO con lo que pide prepareToPlay() a 48 kHz
    // ((int64_t) (kMaxCaptureSeconds * sampleRate) + 1). Sin ese +1, el primer
    // prepareToPlay() a 48 kHz siempre creia que hacia falta un buffer mas
    // grande y lo re-creaba en blanco.
    constexpr int64_t kDefaultMaxCaptureSamples = 48000LL * (int64_t) kMaxCaptureSeconds + 1;
    // Tope de secciones por captura. Con archivos largos y sensibilidad fina
    // (percusion densa, p.ej. congas de varios minutos) 1024 se quedaba corto
    // y se llegaba al limite en silencio: "Dividir Automaticamente" lo
    // truncaba sin avisar, y despues ya no dejaba agregar mas lineas a mano
    // (eso fue justamente lo que paso con el Umbral silencio: al bajarlo se
    // generaron mas de 1024 cortes candidatos y se trunco ahi, sin aviso).
    constexpr int     kMaxSections       = 8192;
    constexpr int     kMaxUndoSteps      = 100;
    constexpr float   kSilenceFloor      = 1.0e-4f;
    constexpr int64_t kNoPlayhead        = std::numeric_limits<int64_t>::min();
    constexpr int     kRulerH            = 18;
    constexpr int     kScrollH           = 14;

    // Modo aislamiento: estado forzado por seccion (Alt+click + botones).
    enum : int8_t { kOvAuto = 0, kOvFollowPrev = 1, kOvKeep = 2, kOvAtten = 3, kOvErase = 4 };

    // BLOQUEO: un rango fijo del audio [s, e) cuya ganancia ya quedo decidida
    // por el usuario (atenuada con Aplicar/Nivelar en modo aislamiento,
    // eliminada, "Mantener" o "Igual al anterior"). Sus bordes son cortes
    // FIJOS: redividir (con cualquier Sensibilidad o Umbral de silencio),
    // Nivelar o Aplicar de nuevo NUNCA los quitan ni los mueven, y la
    // seccion nunca vuelve a su volumen original por su cuenta. Solo cambia
    // si el usuario lo decide (Mantener/Igual al anterior encima, quitar su
    // linea a mano, Deshacer o Limpiar).
    struct Lock
    {
        int64_t s = 0, e = 0;
        int8_t  kind = kOvKeep;
        float   gain = 1.0f; // solo se usa en kOvAtten
    };

    juce::String T (const char* utf8) { return juce::String::fromUTF8 (utf8); }

    juce::String formatTime (double sec, int decimals)
    {
        if (sec < 0.0) sec = 0.0;
        const int m = (int) std::floor (sec / 60.0);
        const double s = sec - (double) m * 60.0;
        juce::String ss = juce::String (s, decimals);
        if (s < 10.0) ss = "0" + ss;
        return juce::String (m) + ":" + ss;
    }

    struct GainMap
    {
        int     count  = 0;
        int64_t length = 0;
        int64_t minLen = 0;
        int64_t start[kMaxSections] {};
        float   gain[kMaxSections]  {};
    };

    inline float gainAt (const GainMap& m, int64_t t, int64_t fade) noexcept
    {
        if (m.count <= 0 || t < 0 || t >= m.length)
            return 1.0f;
        int lo = 0, hi = m.count - 1;
        while (lo < hi)
        {
            const int mid = (lo + hi + 1) / 2;
            if (m.start[mid] <= t) lo = mid; else hi = mid - 1;
        }
        const float g = m.gain[lo];
        if (fade > 1)
        {
            const int64_t half = fade / 2;
            if (lo > 0)
            {
                const int64_t d = t - (m.start[lo] - half);
                if (d >= 0 && d < fade)
                {
                    const float f  = ((float) d + 0.5f) / (float) fade;
                    const float gp = m.gain[lo - 1];
                    return gp + (g - gp) * f;
                }
            }
            if (lo + 1 < m.count)
            {
                const int64_t d = t - (m.start[lo + 1] - half);
                if (d >= 0 && d < fade)
                {
                    const float f  = ((float) d + 0.5f) / (float) fade;
                    const float gn = m.gain[lo + 1];
                    return g + (gn - g) * f;
                }
            }
        }
        return g;
    }

    // Busca, en un mapa de ganancias anterior, la ganancia que se le aplicaba a
    // la MUESTRA MAS FUERTE (el pico) dentro del rango nuevo [s, e). Esto es lo
    // que le permite a una seccion "recordar" su ganancia correcta aunque la
    // cantidad de secciones haya cambiado al redividir (p.ej. al mover
    // Sensibilidad, agregar un corte a mano, o borrar otra seccion) - antes se
    // exigia que el numero de secciones fuera IGUAL para heredar algo, y si
    // no, se reseteaba a 1.0 (volumen crudo), lo cual deshacia cualquier
    // atenuacion previa con solo redividir.
    //
    // La primera version de esto comparaba por SOLAPAMIENTO (cuantas muestras
    // en comun hay con cada seccion vieja) en vez de por indice. Eso arregló
    // el reseteo en bloque, pero tiene su propia falla: un golpe corto seguido
    // de una cola larga y silenciosa es, en cantidad de muestras, sobre todo
    // silencio. Si los cortes se movieron apenas un poco desde el ultimo
    // analisis, la seccion nueva del golpe puede terminar con MAS muestras en
    // comun con una seccion vieja vecina y silenciosa que con la seccion vieja
    // que de verdad correspondia a ese golpe - heredando entonces la ganancia
    // (atenuada) de un vecino silencioso, aunque el golpe en si nunca debia
    // atenuarse. Eso fue justo lo que paso: al borrar una seccion de silencio
    // con "Eliminar", la seccion del golpe inmediatamente a su izquierda
    // amanecia atenuada, como si estuvieran encadenadas.
    //
    // Anclar la busqueda al PICO real evita ese error: la identidad de una
    // seccion para el oido la define su sonido mas fuerte, no cuanto silencio
    // arrastra detras.
    inline float inheritedGainFor (const GainMap& oldMap, const std::vector<float>& capture,
                                    int64_t s, int64_t e, float fallback) noexcept
    {
        if (oldMap.count <= 0 || e <= s)
            return fallback;
        const int64_t hi = std::min (e, (int64_t) capture.size());
        int64_t peakPos = s;
        float   peakVal = -1.0f;
        for (int64_t t = s; t < hi; ++t)
        {
            const float v = std::abs (capture[(size_t) t]);
            if (v > peakVal) { peakVal = v; peakPos = t; }
        }
        int lo = 0, h = oldMap.count - 1;
        while (lo < h)
        {
            const int mid = (lo + h + 1) / 2;
            if (oldMap.start[mid] <= peakPos) lo = mid; else h = mid - 1;
        }
        return oldMap.gain[lo];
    }
}

class NivelPluginEditor;

class NivelPluginProcessor : public juce::AudioProcessor,
                             private juce::Timer
{
public:
    NivelPluginProcessor()
        : AudioProcessor (BusesProperties()
                              .withInput  ("Input",  juce::AudioChannelSet::mono(), true)
                              .withOutput ("Output", juce::AudioChannelSet::mono(), true)),
          apvts (*this, nullptr, "STATE", createLayout())
    {
        capture.assign ((size_t) maxCaptureSamples.load(), 0.0f);
        targetParam    = apvts.getRawParameterValue ("target");
        fadeParam      = apvts.getRawParameterValue ("fade");
        zeroCrossParam = apvts.getRawParameterValue ("zerocross");
        threshParam    = apvts.getRawParameterValue ("silthresh");
        minSilParam    = apvts.getRawParameterValue ("minsil");
        applyParam     = apvts.getRawParameterValue ("apply");
        autoStopParam  = apvts.getRawParameterValue ("autostop");
        isoEnableParam  = apvts.getRawParameterValue ("isoenable");
        isoThreshParam  = apvts.getRawParameterValue ("isothresh");
        isoAttenParam   = apvts.getRawParameterValue ("isoatten");
        isoAttenDbParam = apvts.getRawParameterValue ("isoattendb");
        // Busqueda de la posicion de una captura (ver runPendingLocate()):
        // se hace en el hilo de mensajes, nunca en el hilo de audio.
        startTimerHz (10);
    }

    ~NivelPluginProcessor() override
    {
        stopTimer();
    }

    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout()
    {
        using namespace juce;
        AudioProcessorValueTreeState::ParameterLayout layout;
        layout.add (std::make_unique<AudioParameterFloat> (
            ParameterID { "target", 1 }, "Nivel Objetivo",
            NormalisableRange<float> (-60.0f, 0.0f, 0.1f), -18.0f,
            AudioParameterFloatAttributes().withLabel ("dBFS")));
        layout.add (std::make_unique<AudioParameterFloat> (
            ParameterID { "fade", 1 }, "Crossfade",
            NormalisableRange<float> (0.0f, 5.0f, 0.1f), 5.0f,
            AudioParameterFloatAttributes().withLabel ("ms")));
        layout.add (std::make_unique<AudioParameterBool> (
            ParameterID { "zerocross", 1 }, "Cortes en cruce por cero", true));
        layout.add (std::make_unique<AudioParameterFloat> (
            ParameterID { "silthresh", 1 }, "Umbral de silencio",
            NormalisableRange<float> (-90.0f, -10.0f, 1.0f), -40.0f,
            AudioParameterFloatAttributes().withLabel ("dBFS")));
        layout.add (std::make_unique<AudioParameterFloat> (
            ParameterID { "minsil", 1 }, "Sensibilidad",
            NormalisableRange<float> (20.0f, 1000.0f, 10.0f), 150.0f,
            AudioParameterFloatAttributes().withLabel ("ms")));
        layout.add (std::make_unique<AudioParameterBool> (
            ParameterID { "apply", 1 }, "Aplicar ganancia", true));
        layout.add (std::make_unique<AudioParameterBool> (
            ParameterID { "autostop", 1 }, "Detener captura al parar", true));
        // Modo aislamiento (opcional, desactivado por defecto): separa secciones de
        // "sangrado"/fuga de otros instrumentos (ej. congas, bateria) para que no se
        // nivelen igual que el instrumento principal.
        layout.add (std::make_unique<AudioParameterBool> (
            ParameterID { "isoenable", 1 }, "Modo aislamiento", false));
        layout.add (std::make_unique<AudioParameterFloat> (
            ParameterID { "isothresh", 1 }, "Umbral de aislamiento",
            // Mas recorrido hacia arriba (-5 en vez de -10) y en decimales, no solo enteros.
            NormalisableRange<float> (-90.0f, -5.0f, 0.1f), -24.0f,
            AudioParameterFloatAttributes().withLabel ("dBFS")));
        layout.add (std::make_unique<AudioParameterBool> (
            ParameterID { "isoatten", 1 }, "Secciones aisladas: atenuar", true));
        layout.add (std::make_unique<AudioParameterFloat> (
            ParameterID { "isoattendb", 1 }, "Atenuacion de aislamiento",
            // Ahora en numeros negativos: representa directamente cuanto se baja (ej. -10 dB).
            NormalisableRange<float> (-60.0f, 0.0f, 0.1f), -6.0f,
            AudioParameterFloatAttributes().withLabel ("dB")));
        return layout;
    }

    void prepareToPlay (double sampleRate, int) override
    {
        currentSR.store (sampleRate);
        const double csr = captureSR.load();
        if (csr > 0.0 && std::abs (csr - sampleRate) > 0.5)
            clearAll();

        // El tope de captura es en SEGUNDOS (kMaxCaptureSeconds), no en muestras fijas:
        // a mayor sample rate, se necesitan mas muestras para cubrir los mismos minutos.
        //
        // Si hace falta mas espacio, el buffer CRECE conservando lo que ya
        // tiene. Antes se re-creaba en blanco (y se ponia captureLen=0): si el
        // host llamaba a prepareToPlay() DESPUES de cargar el proyecto
        // (setStateInformation), la captura recien restaurada se borraba.
        const int64_t needed = (int64_t) (kMaxCaptureSeconds * sampleRate) + 1;
        if (needed > maxCaptureSamples.load())
        {
            capture.resize ((size_t) needed, 0.0f);
            maxCaptureSamples.store (needed);
            ++revision;
        }
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        return l.getMainInputChannelSet()  == juce::AudioChannelSet::mono()
            && l.getMainOutputChannelSet() == juce::AudioChannelSet::mono();
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        const int n = buffer.getNumSamples();
        if (buffer.getNumChannels() < 1 || n <= 0)
            return;
        const int64_t capMax = maxCaptureSamples.load();
        for (int ch = 1; ch < buffer.getNumChannels(); ++ch)
            buffer.clear (ch, 0, n);
        float* data = buffer.getWritePointer (0);

        int64_t hostPos = 0;
        bool havePos = false, playing = false;
        if (auto* ph = getPlayHead())
        {
            const auto infoOpt = ph->getPosition();
            if (infoOpt.hasValue())
            {
                const auto& info = *infoOpt;
                playing = info.getIsPlaying();
                const auto t = info.getTimeInSamples();
                if (t.hasValue())
                {
                    hostPos = *t;
                    havePos = true;
                }
            }
        }
        hostPlaying.store (playing);
        playheadIdx.store ((havePos && hasStart.load()) ? hostPos - captureStartHost.load()
                                                        : kNoPlayhead);

        if (punchArmed.load())
        {
            if (havePos && playing && hasStart.load())
            {
                int64_t idx = hostPos - captureStartHost.load();
                const int64_t ps = punchStart.load(), pe = punchEnd.load();
                const int64_t expected = punchLastIdx.load();
                if (expected >= 0)
                {
                    const int64_t seekGuardSamples = std::max<int64_t> (
                        kJitterGuardSamples,
                        (int64_t) std::llround (kSeekGuardSeconds * currentSR.load()));
                    if (std::abs (idx - expected) <= seekGuardSamples)
                        idx = expected;
                }
                float* cap = capture.data();
                bool wroteAny = false;
                for (int i = 0; i < n; ++i)
                {
                    const int64_t j = idx + i;
                    if (j >= ps && j < pe && j >= 0 && j < capMax)
                    {
                        cap[j] = data[i];
                        wroteAny = true;
                    }
                }
                punchLastIdx.store (idx + n);
                if (wroteAny)
                    captureRev.fetch_add (1, std::memory_order_relaxed);
                if (idx + n >= pe)
                {
                    // Se termino de regrabar todo el rango seleccionado.
                    punchArmed.store (false);
                    punchLastIdx.store (-1);
                    ++revision;
                }
                else if (wroteAny)
                    ++revision;
                return; // mientras se regraba, no se reproduce el audio procesado (igual que una captura normal)
            }
            return;
        }

        if (captureArmed.load())
        {
            if (havePos && playing)
            {
                if (! hasStart.load())
                {
                    // "Continuar Captura" sobre una captura cuya posicion en
                    // el proyecto todavia no se conoce (ver runPendingLocate()):
                    // primero hay que ubicarla. Si se anclara aqui, se
                    // escribiria el audio nuevo ENCIMA del comienzo de la
                    // captura existente, en el lugar equivocado.
                    if (bufferValid.load() && captureLen.load() > 0)
                    {
                        feedLocator (data, n, hostPos);
                        return;
                    }
                    captureStartHost.store (hostPos);
                    hasStart.store (true);
                }
                if (! capturing.load())
                {
                    capturing.store (true);
                }
                int64_t idx = hostPos - captureStartHost.load();
                if (idx < 0)
                    return;
                // Si veniamos grabando de forma continua, un micro-salto en la
                // posicion que reporta el host (jitter de driver/DAW de unas pocas
                // muestras) no debe dejar un hueco de silencio real en la captura:
                // seguimos de forma secuencial en vez de saltar. Un salto grande
                // (una busqueda real del usuario) si se respeta.
                const int64_t expected = lastCaptureIdx.load();
                if (expected >= 0)
                {
                    // Antes solo se perdonaba un "jitter" minusculo (unas pocas
                    // muestras). Pero se observo que, justo al arrancar una
                    // captura, el host (p.ej. Luna/Pro Tools) a veces reporta
                    // una posicion de transporte que en el primer par de
                    // bloques no es perfectamente continua con la real (un
                    // desfase de hasta varios cientos de muestras), y eso
                    // dejaba un hueco de silencio real justo despues de la
                    // transiente inicial (la primera onda capturada quedaba
                    // "partida": transiente, hueco, y el resto de la onda).
                    // Ahora seguimos de forma SECUENCIAL (sin huecos) salvo que
                    // el salto sea realmente grande (una busqueda real del
                    // usuario, no un desfase de arranque del host).
                    const int64_t seekGuardSamples = std::max<int64_t> (
                        kJitterGuardSamples,
                        (int64_t) std::llround (kSeekGuardSeconds * currentSR.load()));
                    if (std::abs (idx - expected) <= seekGuardSamples)
                        idx = expected;
                }
                float* cap = capture.data();
                for (int i = 0; i < n; ++i)
                {
                    const int64_t j = idx + i;
                    if (j >= 0 && j < capMax)
                        cap[j] = data[i];
                }
                captureRev.fetch_add (1, std::memory_order_relaxed);
                const int64_t end = std::min<int64_t> (idx + n, capMax);
                if (end > captureLen.load())
                    captureLen.store (end);
                lastCaptureIdx.store (idx + n);
                if (idx + n >= capMax)
                {
                    capturing.store (false);
                    captureArmed.store (false);
                    lastCaptureIdx.store (-1);
                }
                return;
            }
            else if (havePos && ! playing && capturing.load() && autoStopParam->load() > 0.5f)
            {
                capturing.store (false);
                captureArmed.store (false);
                lastCaptureIdx.store (-1);
                ++revision;
                return;
            }
            else if (! havePos)
            {
                int64_t idx = seqPos.load();
                seqPos.store (idx + n);
                float* cap = capture.data();
                for (int i = 0; i < n; ++i)
                {
                    const int64_t j = idx + i;
                    if (j >= 0 && j < capMax)
                        cap[j] = data[i];
                }
                captureRev.fetch_add (1, std::memory_order_relaxed);
                const int64_t end = std::min<int64_t> (idx + n, capMax);
                if (end > captureLen.load())
                    captureLen.store (end);
                capturing.store (true);
                return;
            }
            return;
        }

        if (! license.isActivated())
            return;

        // Captura restaurada cuya posicion en el proyecto no se conoce todavia:
        // mientras el usuario reproduce la pista, se toma un pedazo del audio
        // que entra para ubicarlo dentro de la captura (runPendingLocate()).
        // Hasta que quede ubicada, el audio pasa tal cual (sin procesar) -
        // nunca corrido en el tiempo.
        if (havePos && playing && ! hasStart.load() && bufferValid.load() && captureLen.load() > 0)
        {
            feedLocator (data, n, hostPos);
            return;
        }

        // REPRODUCCION - Aplicar ganancia SIEMPRE ON, ya no se puede apagar
        if (! havePos || ! playing || ! hasStart.load())
            return;
        const uint32_t v = mapVersion.load (std::memory_order_acquire);
        if (v != cachedVersion)
        {
            const juce::SpinLock::ScopedTryLockType lock (mapLock);
            if (lock.isLocked())
            {
                cachedMap = sharedMap;
                cachedVersion = v;
            }
        }
        if (cachedMap.count <= 0)
            return;
        const int64_t base = hostPos - captureStartHost.load();
        if (base + n <= 0 || base >= cachedMap.length)
            return;
        const int64_t fade = std::min<int64_t> (
            cachedMap.minLen,
            (int64_t) std::llround ((double) fadeParam->load() * 0.001 * currentSR.load()));
        const bool useBuffer = bufferValid.load();
        const float* cap = capture.data();
        for (int i = 0; i < n; ++i)
        {
            const int64_t j = base + i;
            const float g = gainAt (cachedMap, j, fade);
            if (useBuffer && j >= 0 && j < cachedMap.length)
                data[i] = cap[j] * g;
            else
                data[i] *= g;
        }
    }

    void startCapture()
    {
        if (! license.isActivated())
            return;
        if (bufferValid.load() && captureLen.load() > 0)
        {
            capturing.store (false);
            captureArmed.store (true);
            lastCaptureIdx.store (-1);
            ++revision;
            return;
        }
        capturing.store (false);
        captureArmed.store (false);
        captureLen.store (0);
        hasStart.store (false);
        seqPos.store (0);
        lastCaptureIdx.store (-1);
        cuts.clear();
        locks.clear();
        useful.clear();
        cutsDirty = false;
        undoStack.clear();
        redoStack.clear();
        setGainMap (GainMap(), false);
        std::fill (capture.begin(), capture.end(), 0.0f);
        captureRev.fetch_add (1, std::memory_order_relaxed);
        captureSR.store (currentSR.load());
        bufferValid.store (true);
        ++revision;
        captureArmed.store (true);
    }

    void stopCapture()
    {
        capturing.store (false);
        captureArmed.store (false);
        lastCaptureIdx.store (-1);
        ++revision;
    }

    void clearAll()
    {
        capturing.store (false);
        captureArmed.store (false);
        captureLen.store (0);
        hasStart.store (false);
        seqPos.store (0);
        lastCaptureIdx.store (-1);
        cuts.clear();
        locks.clear();
        useful.clear();
        cutsDirty = false;
        undoStack.clear();
        redoStack.clear();
        setGainMap (GainMap(), false);
        std::fill (capture.begin(), capture.end(), 0.0f);
        captureRev.fetch_add (1, std::memory_order_relaxed);
        bufferValid.store (false);
        captureSR.store (0.0);
        ++revision;
    }

    bool analyze()
    {
        if (! license.isActivated())
            return false;
        if (! bufferValid.load())
            return false;
        stopCapture();
        const int64_t len = captureLen.load();
        if (len <= 0)
            return false;
        pushUndo();
        // Zero-cross SIEMPRE ON (menos en los bordes de bloqueos, que son fijos)
        snapFreeCuts();
        normaliseCuts (len);
        std::vector<int64_t> b;
        b.push_back (0);
        b.insert (b.end(), cuts.begin(), cuts.end());
        b.push_back (len);
        GainMap m;
        m.length = len;
        m.count  = (int) b.size() - 1;
        m.minLen = len;
        const double targetLin = juce::Decibels::decibelsToGain ((double) targetParam->load());
        const bool   isoEnabled   = isoEnableParam->load() > 0.5f;
        const double isoThreshLin = juce::Decibels::decibelsToGain ((double) isoThreshParam->load());
        const bool   isoAttenMode = isoAttenParam->load() > 0.5f; // true = Atenuar, false = Dejar igual
        const double isoAttenLin  = juce::Decibels::decibelsToGain ((double) isoAttenDbParam->load());
        // Las secciones ya atenuadas siguen la Atenuacion (dB) actual.
        if (isoEnabled && isoAttenMode)
            for (auto& L : locks)
                if (L.kind == kOvAtten)
                    L.gain = (float) isoAttenLin;
        std::vector<Lock> newLocks;
        for (int k = 0; k < m.count; ++k)
        {
            const int64_t s = b[(size_t) k], e = b[(size_t) k + 1];
            m.start[k] = s;
            m.minLen   = std::min (m.minLen, e - s);

            // Bloqueada: su ganancia ya esta decidida, Nivelar no la toca.
            if (const Lock* L = lockFor (s, e))
            {
                m.gain[k] = lockedGain (*L, k > 0 ? m.gain[k - 1] : 1.0f);
                continue;
            }
            float peak = 0.0f;
            for (int64_t j = s; j < e; ++j)
                peak = std::max (peak, std::abs (capture[(size_t) j]));
            if (isoEnabled && peak <= (float) isoThreshLin && ! overlapsUseful (s, e))
            {
                // ROJO: se atenua y queda BLOQUEADA (ya no vuelve aunque se
                // cambie el umbral, la sensibilidad o se redivida). Lo marcado
                // como util ("Mantener") nunca entra aqui: se nivela normal.
                if (isoAttenMode)
                {
                    m.gain[k] = (float) isoAttenLin;
                    newLocks.push_back ({ s, e, kOvAtten, m.gain[k] });
                }
                else
                    m.gain[k] = 1.0f;
            }
            else
            {
                // Por encima del umbral: se nivela normal.
                m.gain[k] = (peak > kSilenceFloor) ? (float) (targetLin / (double) peak) : 1.0f;
            }
        }
        for (const auto& nl : newLocks)
            putLock (nl);
        setGainMap (m, true);
        cutsDirty = false;
        ++revision;
        return true;
    }

    // Boton "Aplicar" de Modo aislamiento: atenua (o deja igual, segun el switch)
    // las secciones que hoy quedan bajo el umbral, y las BLOQUEA (ya no vuelven
    // a su volumen original por nada). A proposito NO requiere haberle dado
    // "Nivelar" antes. Lo que "Aplicar" no toca (arriba del umbral) se deja
    // tal cual estaba (1.0 si todavia no se ha nivelado nada).
    bool applyIsolationAttenuation()
    {
        if (! license.isActivated())
            return false;
        if (! bufferValid.load())
            return false;
        const int64_t len = captureLen.load();
        if (len <= 0)
            return false;
        pushUndo();
        snapFreeCuts();
        normaliseCuts (len);
        std::vector<int64_t> b;
        b.push_back (0);
        b.insert (b.end(), cuts.begin(), cuts.end());
        b.push_back (len);
        const GainMap oldMap = getGainMapCopy();
        GainMap m;
        m.length = len;
        m.count  = (int) b.size() - 1;
        m.minLen = len;
        const bool   isoEnabled   = isoEnableParam->load() > 0.5f;
        const double isoThreshLin = juce::Decibels::decibelsToGain ((double) isoThreshParam->load());
        const bool   isoAttenMode = isoAttenParam->load() > 0.5f; // true = Atenuar, false = Dejar igual
        const double isoAttenLin  = juce::Decibels::decibelsToGain ((double) isoAttenDbParam->load());
        if (isoEnabled && isoAttenMode)
            for (auto& L : locks)
                if (L.kind == kOvAtten)
                    L.gain = (float) isoAttenLin;
        std::vector<Lock> newLocks;
        for (int k = 0; k < m.count; ++k)
        {
            const int64_t s = b[(size_t) k], e = b[(size_t) k + 1];
            m.start[k] = s;
            m.minLen   = std::min (m.minLen, e - s);
            if (const Lock* L = lockFor (s, e))
            {
                m.gain[k] = lockedGain (*L, k > 0 ? m.gain[k - 1] : 1.0f);
                continue;
            }
            float peak = 0.0f;
            for (int64_t j = s; j < e; ++j)
                peak = std::max (peak, std::abs (capture[(size_t) j]));
            const bool red = isoEnabled && peak <= (float) isoThreshLin && ! overlapsUseful (s, e);
            if (red && isoAttenMode)
            {
                m.gain[k] = (float) isoAttenLin;
                newLocks.push_back ({ s, e, kOvAtten, m.gain[k] });
            }
            else if (red)
                m.gain[k] = 1.0f; // "Dejar igual"
            else
                // Arriba del umbral: eso es trabajo de "Nivelar", no de "Aplicar".
                m.gain[k] = inheritedGainFor (oldMap, capture, s, e, 1.0f);
        }
        for (const auto& nl : newLocks)
            putLock (nl);
        setGainMap (m, true);
        cutsDirty = false;
        ++revision;
        return true;
    }

    void autoSplit()
    {
        if (! license.isActivated())
            return;
        if (! bufferValid.load())
            return;
        stopCapture();
        const int64_t len = captureLen.load();
        const double  sr  = currentSR.load();
        const int64_t win = std::max<int64_t> (16, (int64_t) (0.020 * sr));
        const int64_t hop = std::max<int64_t> (8, win / 2);
        if (len < win * 4)
            return;
        pushUndo();

        // Antes de recalcular los cortes: se guardan los limites donde HOY una
        // seccion queda aislada (su pico cae bajo el umbral rojo) justo al lado
        // de una que no. Esos limites se preservan pase lo que pase con la
        // nueva Sensibilidad, para que redividir nunca pueda fusionar algo ya
        // aislado con un vecino mas fuerte dentro de una misma seccion nueva.
        // Eso era lo que hacia "reaparecer" lo ya atenuado: al fusionarse en
        // una sola seccion, el pico de esa seccion pasaba a ser el del vecino
        // fuerte, y ni el candado rojo ni el azul volvian a detectarla como
        // aislada, sin importar que el mapa de ganancias se heredara bien.
        std::vector<int64_t> protectedCuts;
        if (isoEnableParam->load() > 0.5f)
        {
            const GainMap oldMap = getGainMapCopy();
            if (oldMap.count > 1)
            {
                const double isoThreshLin = juce::Decibels::decibelsToGain ((double) isoThreshParam->load());
                auto isIsolated = [&] (int j)
                {
                    const int64_t s = oldMap.start[j];
                    const int64_t e = (j + 1 < oldMap.count) ? oldMap.start[j + 1] : oldMap.length;
                    // Onda util ("Mantener"): no cuenta como aislada, asi su
                    // linea queda libre para juntarse con la onda vecina.
                    if (overlapsUseful (s, e))
                        return false;
                    float peak = 0.0f;
                    for (int64_t t = s; t < e; ++t)
                        peak = std::max (peak, std::abs (capture[(size_t) t]));
                    return peak <= (float) isoThreshLin;
                };
                bool prevIso = isIsolated (0);
                for (int j = 1; j < oldMap.count; ++j)
                {
                    const bool thisIso = isIsolated (j);
                    if (thisIso != prevIso)
                        protectedCuts.push_back (oldMap.start[j]);
                    prevIso = thisIso;
                }
            }
        }

        const float thr = (float) juce::Decibels::decibelsToGain ((double) threshParam->load());
        const int minRun = std::max (1, (int) std::llround ((double) minSilParam->load() * 0.001 * sr / (double) hop));
        std::vector<float> env;
        env.reserve ((size_t) (len / hop) + 1);
        for (int64_t p = 0; p + win <= len; p += hop)
        {
            double acc = 0.0;
            for (int64_t j = p; j < p + win; ++j)
            {
                const double x = (double) capture[(size_t) j];
                acc += x * x;
            }
            env.push_back ((float) std::sqrt (acc / (double) win));
        }
        std::vector<int64_t> found;
        int runStart = -1;
        for (size_t i = 0; i <= env.size(); ++i)
        {
            const bool silent = (i < env.size()) && env[i] < thr;
            if (silent)
            {
                if (runStart < 0) runStart = (int) i;
            }
            else if (runStart >= 0)
            {
                const int runEnd = (int) i - 1;
                const int runLen = runEnd - runStart + 1;
                if (runLen >= minRun && runStart > 0 && i < env.size())
                    found.push_back ((int64_t) ((runStart + runEnd) / 2) * hop + win / 2);
                runStart = -1;
            }
        }
        found.insert (found.end(), protectedCuts.begin(), protectedCuts.end());
        std::sort (found.begin(), found.end());
        found.erase (std::unique (found.begin(), found.end()), found.end());
        cuts = std::move (found);
        // Los cortes nuevos se ajustan al cruce por cero; los bordes de las
        // secciones BLOQUEADAS (atenuadas/eliminadas/forzadas) se agregan tal
        // cual y nunca se quitan ni se mueven (normaliseCuts), y no queda
        // ningun corte nuevo por dentro de ellas. Asi redividir con otra
        // Sensibilidad o Umbral de silencio no puede "des-atenuar" nada.
        for (auto& c : cuts)
            c = snapToZeroCrossing (c);
        normaliseCuts (len);
        cutsDirty = true;
        ++revision;
    }

    void addCut (int64_t pos)
    {
        const int64_t len = captureLen.load();
        if (pos <= 0 || pos >= len || (int) cuts.size() >= kMaxSections - 1)
            return;
        pushUndo();
        // Un corte a mano DENTRO de una seccion bloqueada la parte en dos
        // bloqueos iguales (no la desbloquea).
        for (size_t i = 0; i < locks.size(); ++i)
        {
            if (pos > locks[i].s && pos < locks[i].e)
            {
                Lock right = locks[i];
                right.s = pos;
                locks[i].e = pos;
                locks.insert (locks.begin() + (std::ptrdiff_t) i + 1, right);
                break;
            }
        }
        cuts.push_back (pos);
        std::sort (cuts.begin(), cuts.end());
        cuts.erase (std::unique (cuts.begin(), cuts.end()), cuts.end());
        cutsDirty = true;
        ++revision;
    }

    void removeCut (int i)
    {
        if (i < 0 || i >= (int) cuts.size())
            return;
        pushUndo();
        // Quitar A MANO (clic derecho) la linea de una seccion bloqueada es
        // la forma explicita de desbloquearla: se quitan los bloqueos que
        // usan ese borde.
        const int64_t c = cuts[(size_t) i];
        locks.erase (std::remove_if (locks.begin(), locks.end(),
                                     [c] (const Lock& L) { return L.s == c || L.e == c; }),
                     locks.end());
        cuts.erase (cuts.begin() + i);
        cutsDirty = true;
        ++revision;
    }

    // Franja de clic derecho: borra todas las lineas LIBRES dentro de [a, b]
    // (una sola entrada de Deshacer). Las lineas que encierran secciones
    // bloqueadas (atenuadas/eliminadas/Igual al anterior) NO se tocan aqui,
    // para no perder una atenuacion por arrastrar de mas; esas solo se
    // quitan una por una con clic derecho.
    int removeCutsInRange (int64_t a, int64_t b)
    {
        if (b < a) std::swap (a, b);
        std::vector<int64_t> keep;
        int removed = 0;
        for (const auto c : cuts)
        {
            if (c >= a && c <= b && ! isLockEdge (c))
                ++removed;
            else
                keep.push_back (c);
        }
        if (removed == 0)
            return 0;
        pushUndo();
        cuts = std::move (keep);
        cutsDirty = true;
        ++revision;
        return removed;
    }

    void beginEdit() { pushUndo(); }

    void moveCut (int i, int64_t pos)
    {
        if (i < 0 || i >= (int) cuts.size())
            return;
        const int64_t len = captureLen.load();
        const int64_t lo = (i > 0 ? cuts[(size_t) i - 1] : 0) + 1;
        const int64_t hi = (i + 1 < (int) cuts.size() ? cuts[(size_t) i + 1] : len) - 1;
        if (hi < lo)
            return;
        const int64_t old = cuts[(size_t) i];
        cuts[(size_t) i] = juce::jlimit (lo, hi, pos);
        moveLockEdge (old, cuts[(size_t) i]); // arrastrar la linea mueve el borde del bloqueo con ella
        cutsDirty = true;
        ++revision;
    }

    void snapCut (int i)
    {
        if (i < 0 || i >= (int) cuts.size())
            return;
        const int64_t len = captureLen.load();
        const int64_t lo = (i > 0 ? cuts[(size_t) i - 1] : 0) + 1;
        const int64_t hi = (i + 1 < (int) cuts.size() ? cuts[(size_t) i + 1] : len) - 1;
        if (hi < lo)
            return;
        const int64_t old = cuts[(size_t) i];
        cuts[(size_t) i] = juce::jlimit (lo, hi, snapToZeroCrossing (cuts[(size_t) i]));
        moveLockEdge (old, cuts[(size_t) i]);
        ++revision;
    }

    int64_t snapIfEnabled (int64_t pos) const
    {
        return snapToZeroCrossing (pos);
    }

    bool canUndo() const noexcept { return ! undoStack.empty(); }
    bool canRedo() const noexcept { return ! redoStack.empty(); }

    void undo()
    {
        if (undoStack.empty())
            return;
        const Snapshot target = undoStack.back();
        undoStack.pop_back();
        redoStack.push_back (snapshotWithComplementaryPatch (target));
        restoreSnapshot (target);
    }

    void redo()
    {
        if (redoStack.empty())
            return;
        const Snapshot target = redoStack.back();
        redoStack.pop_back();
        undoStack.push_back (snapshotWithComplementaryPatch (target));
        restoreSnapshot (target);
    }

    const std::vector<float>& getCapture() const noexcept { return capture; }
    int64_t  getCaptureLength() const noexcept { return captureLen.load(); }
    bool     isCapturing()      const noexcept { return capturing.load(); }
    bool     isArmed()          const noexcept { return captureArmed.load(); }
    bool     isBufferValid()    const noexcept { return bufferValid.load(); }
    bool     isAnalyzed()       const noexcept { return analyzed.load(); }
    bool     areCutsDirty()     const noexcept { return cutsDirty; }
    bool     isHostPlaying()    const noexcept { return hostPlaying.load(); }
    bool     isHostStartKnown() const noexcept { return hasStart.load(); }
    int64_t  getCaptureStartHost() const noexcept { return captureStartHost.load(); }
    int64_t  getPlayheadIndex() const noexcept { return playheadIdx.load(); }
    uint32_t getRevision()      const noexcept { return revision.load(); }
    double   getSampleRate()    const noexcept { return currentSR.load(); }
    float    getFadeMs()        const noexcept { return fadeParam->load(); }
    std::vector<int64_t> getCuts() const { return cuts; }

    // Modo aislamiento: forzado manual por seccion (Alt+click + botones Automatico/Nivelar/Aislar/Mantener)
    bool isIsolationEnabled() const noexcept { return isoEnableParam->load() > 0.5f; }
    float getIsolationThreshDb() const noexcept { return isoThreshParam->load(); }
    // Estado de cada seccion segun los bloqueos (para la vista y los botones).
    std::vector<int8_t> getSectionOverrides() const
    {
        const int64_t len = captureLen.load();
        std::vector<int64_t> b;
        b.push_back (0);
        b.insert (b.end(), cuts.begin(), cuts.end());
        b.push_back (len);
        std::vector<int8_t> out (b.size() > 1 ? b.size() - 1 : 1, kOvAuto);
        for (size_t k = 0; k + 1 < b.size(); ++k)
            if (const Lock* L = lockFor (b[k], b[k + 1]))
                out[k] = L->kind;
        return out;
    }

    // "Igual al anterior" / "Mantener" sobre UNA O VARIAS secciones a la vez.
    // Quedan bloqueadas (sobreviven a redividir, Nivelar y Aplicar). Si TODAS
    // las elegidas ya estaban en ese mismo estado, el boton las suelta
    // (vuelven a ser automaticas en el proximo Nivelar).
    void forceSections (const std::vector<int>& ks, int8_t state)
    {
        if (ks.empty() || (state != kOvKeep && state != kOvFollowPrev))
            return;
        std::vector<std::pair<int64_t, int64_t>> ranges;
        for (int k : ks)
        {
            const auto r = getSectionRange (k);
            if (r.second > r.first)
                ranges.push_back (r);
        }
        if (ranges.empty())
            return;
        pushUndo();
        if (state == kOvKeep)
        {
            // "Mantener" = ONDA UTIL: se le quita la atenuacion/bloqueo (vuelve
            // a sonar a 1.0 ya mismo) y sus lineas quedan LIBRES, para que
            // redividir pueda juntarla con su vecina (p.ej. un golpe pequeno
            // con el grande que lo acompana, y asi Nivelar respeta la
            // dinamica entre los dos). Lo que si se recuerda es que es util:
            // Nivelar/Aplicar nunca la vuelven a aislar/atenuar.
            GainMap m = buildMapKeepingGains();
            for (const auto& r : ranges)
            {
                removeLocksIn (r.first, r.second);
                addUseful (r.first, r.second);
                for (int i = 0; i < m.count; ++i)
                    if (m.start[i] >= r.first && m.start[i] < r.second)
                        m.gain[i] = 1.0f;
            }
            setGainMap (m, true);
            cutsDirty = false;
            ++revision;
            return;
        }
        bool allAlready = true;
        for (const auto& r : ranges)
        {
            const Lock* L = lockFor (r.first, r.second);
            if (L == nullptr || L->kind != state)
                allAlready = false;
        }
        for (const auto& r : ranges)
        {
            if (allAlready)
                removeLocksIn (r.first, r.second);
            else
                putLock ({ r.first, r.second, state, 1.0f });
        }
        // Efecto inmediato, sin tener que volver a Nivelar/Aplicar.
        setGainMap (buildMapKeepingGains(), true);
        cutsDirty = false;
        ++revision;
    }

    GainMap getGainMapCopy() const
    {
        const juce::SpinLock::ScopedLockType lock (mapLock);
        return sharedMap;
    }

    // Rango [s,e) en muestras de la seccion k, segun los cortes actuales.
    std::pair<int64_t, int64_t> getSectionRange (int k) const
    {
        const int64_t len = captureLen.load();
        if (k < 0 || len <= 0) return { 0, 0 };
        std::vector<int64_t> b;
        b.push_back (0);
        b.insert (b.end(), cuts.begin(), cuts.end());
        b.push_back (len);
        if (k + 1 >= (int) b.size()) return { 0, 0 };
        return { b[(size_t) k], b[(size_t) k + 1] };
    }

    // Boton "Eliminar": borra (deja en silencio PARA SIEMPRE) el audio de la
    // seccion seleccionada. No toca los cortes/secciones - solo el contenido.
    // Dos cosas, no una sola, para que de verdad se escuche en silencio:
    //  1) Se ponen en 0.0 las muestras crudas de esa seccion. Cero por
    //     cualquier ganancia sigue siendo cero, asi que mientras el plugin siga
    //     usando este audio interno, queda en silencio pase lo que pase despues
    //     (cambiar Sensibilidad, redividir, Nivelar otra vez, etc.).
    //  2) Se escribe gain=0.0 DIRECTAMENTE en el mapa de ganancias actual para
    //     esa seccion. Esto es necesario porque el audio crudo capturado NO se
    //     guarda en el proyecto (solo los cortes y las ganancias) - entonces
    //     cada vez que se recarga el plugin (compilacion nueva, reabrir el
    //     proyecto) el motor vuelve a reproducir el audio en vivo del host
    //     multiplicado por la ganancia guardada, no por este buffer interno. Sin
    //     este segundo paso, la seccion sonaria otra vez al recargar el plugin,
    //     aunque en la vista se siga viendo en silencio (eso fue exactamente lo
    //     que se estaba viendo: se borraba de la imagen pero sonaba igual).
    bool eraseSections (const std::vector<int>& ks)
    {
        if (! license.isActivated() || ! bufferValid.load())
            return false;
        std::vector<std::pair<int64_t, int64_t>> ranges;
        for (int k : ks)
        {
            const auto r = getSectionRange (k);
            if (r.second > r.first)
                ranges.push_back (r);
        }
        if (ranges.empty())
            return false;
        // Una sola entrada de Deshacer para todas, que lleva el audio ORIGINAL
        // de cada seccion (Deshacer lo recupera, no solo las ganancias).
        {
            Snapshot snap = makeSnapshot();
            for (const auto& r : ranges)
                snap.patches.push_back ({ r.first, std::vector<float> (capture.begin() + r.first,
                                                                       capture.begin() + r.second) });
            pushUndo (std::move (snap));
        }
        for (const auto& r : ranges)
        {
            std::fill (capture.begin() + r.first, capture.begin() + r.second, 0.0f);
            putLock ({ r.first, r.second, kOvErase, 0.0f });
            removeUseful (r.first, r.second);
        }
        captureRev.fetch_add (1, std::memory_order_relaxed);
        setGainMap (buildMapKeepingGains(), analyzed.load());
        ++revision;
        return true;
    }

    // Boton "Regrabar seleccion" (punch-in al estilo Melodyne): arma el
    // reemplazo de audio SOLO dentro del rango de la seccion k. Hay que darle
    // Play en el host para que efectivamente se regrabe; se desarma solo en
    // cuanto el transporte termina de pasar por todo el rango.
    bool armPunchRecapture (int kFirst, int kLast)
    {
        if (! license.isActivated() || ! bufferValid.load())
            return false;
        const auto r0 = getSectionRange (kFirst);
        const auto r1 = getSectionRange (kLast);
        const std::pair<int64_t, int64_t> range { r0.first, r1.second };
        if (r0.second <= r0.first || r1.second <= r1.first || range.second <= range.first)
            return false;
        // Lo que se va a regrabar trae audio NUEVO: si alguna de esas
        // secciones estaba eliminada (bloqueada en silencio), se suelta y
        // vuelve a sonar a 1.0 - si no, quedaria muda para siempre.
        {
            bool changed = false;
            GainMap m = buildMapKeepingGains();
            for (auto it = locks.begin(); it != locks.end();)
            {
                if (it->kind == kOvErase && it->s >= range.first && it->e <= range.second)
                {
                    for (int i = 0; i < m.count; ++i)
                        if (m.start[i] >= it->s && m.start[i] < it->e)
                            m.gain[i] = 1.0f;
                    it = locks.erase (it);
                    changed = true;
                }
                else
                    ++it;
            }
            if (changed)
                setGainMap (m, analyzed.load());
        }
        punchStart.store (range.first);
        punchEnd.store (range.second);
        punchLastIdx.store (-1);
        punchArmed.store (true);
        ++revision;
        return true;
    }
    void cancelPunchRecapture()
    {
        punchArmed.store (false);
        punchLastIdx.store (-1);
        ++revision;
    }
    bool isPunchArmed() const noexcept { return punchArmed.load(); }

    // Hay una captura restaurada pero todavia no se sabe en que punto del
    // proyecto empieza (proyectos guardados con una version anterior que no
    // guardaba esa posicion si no se habia dado "Nivelar").
    bool needsLocate() const noexcept
    {
        return bufferValid.load() && captureLen.load() > 0 && ! hasStart.load();
    }
    // Varios intentos seguidos sin poder ubicarla (p.ej. se movio o edito la
    // pista en el DAW despues de capturar).
    bool locateFailing() const noexcept { return locFailCount.load() >= 5; }

    // Ubica la captura dentro del proyecto: busca el pedazo de audio que
    // entro por la pista (tomado en feedLocator) dentro del audio capturado.
    // Como la captura se grabo de esa misma pista, el pedazo aparece tal cual
    // en un solo punto; de ahi sale la posicion exacta de inicio.
    // Corre en el hilo de mensajes (Timer), nunca en el de audio.
    void runPendingLocate()
    {
        const int st = locState.load (std::memory_order_acquire);
        if (st == kLocCooldown)
        {
            if (--locCooldownTicks <= 0)
                locState.store (kLocCollecting, std::memory_order_release);
            return;
        }
        if (st != kLocReady)
            return;
        if (hasStart.load() || ! bufferValid.load())
        {
            locState.store (kLocCollecting, std::memory_order_release);
            return;
        }
        const int64_t k = findProbeInCapture();
        if (k >= 0)
        {
            captureStartHost.store (probeHostStart - k);
            hasStart.store (true);
            locFailCount.store (0);
            ++revision;
            locState.store (kLocCollecting, std::memory_order_release);
        }
        else
        {
            locFailCount.fetch_add (1);
            ++revision;
            locCooldownTicks = 10; // ~1 s antes de intentar con otro pedazo
            locState.store (kLocCooldown, std::memory_order_release);
        }
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "NivelPlugin"; }
    bool acceptsMidi() const override  { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        auto state = apvts.copyState();
        // Cortes y ganancias: se guardan si hay un mapa valido, sin importar si
        // ya se le dio "Nivelar" formalmente (asi "Eliminar"/"Mantener" sobre
        // una captura recien hecha tambien sobreviven a un recargue).
        const auto m = getGainMapCopy();
        if (m.count > 0 && m.length > 0)
        {
            juce::String s;
            for (int k = 0; k < m.count; ++k)
                s << juce::String ((juce::int64) m.start[k]) << ":"
                  << juce::String ((double) m.gain[k], 9) << ";";
            state.setProperty ("gmap",     s, nullptr);
            state.setProperty ("glen",     (juce::int64) m.length, nullptr);
            state.setProperty ("analyzed", analyzed.load(), nullptr);
        }
        if (! locks.empty())
        {
            juce::String ls;
            for (const auto& L : locks)
                ls << juce::String ((juce::int64) L.s) << ":" << juce::String ((juce::int64) L.e) << ":"
                   << (int) L.kind << ":" << juce::String ((double) L.gain, 9) << ";";
            state.setProperty ("locks", ls, nullptr);
        }
        if (! useful.empty())
        {
            juce::String us;
            for (const auto& u : useful)
                us << juce::String ((juce::int64) u.first) << ":" << juce::String ((juce::int64) u.second) << ";";
            state.setProperty ("useful", us, nullptr);
        }
        // 'cstart'/'csr' hacen falta para restaurar la POSICION y la
        // frecuencia de muestreo de cualquier captura guardada, CON o SIN
        // mapa de ganancias todavia (p.ej. una captura recien hecha, antes
        // de darle "Nivelar"). Antes solo se guardaban junto con el mapa de
        // ganancias, asi que una captura sin analizar los perdia al
        // recargar el proyecto -- ver el comentario en setStateInformation().
        //
        // Solo se guarda si la posicion se CONOCE de verdad (hasStart). Si no
        // se conoce, no se inventa: se omite, y al cargar se vuelve a ubicar
        // sola (runPendingLocate). 'cstartOk' marca que el valor es confiable
        // (las versiones anteriores podian guardar un 0 inventado).
        const int64_t lenForMeta = captureLen.load();
        const bool haveSomething = (m.count > 0 && m.length > 0) || (bufferValid.load() && lenForMeta > 0);
        if (haveSomething && hasStart.load())
        {
            state.setProperty ("cstart",   (juce::int64) captureStartHost.load(), nullptr);
            state.setProperty ("cstartOk", true, nullptr);
        }
        if (haveSomething && captureSR.load() > 0.0)
            state.setProperty ("csr", captureSR.load(), nullptr);
        // Audio crudo capturado: se guarda comprimido junto con el proyecto.
        // Sin esto, cerrar y reabrir la sesion del DAW (o simplemente recargar
        // el plugin al instalar una compilacion nueva) borraba por completo el
        // audio ya capturado, aunque los cortes/ganancias sobrevivieran - una
        // captura larga se perdia para siempre y tocaba rehacerla desde cero.
        //
        // getStateInformation() lo puede llamar el host con mucha frecuencia -
        // no solo al guardar el proyecto, sino tambien (segun el DAW) cada vez
        // que se mueve un parametro, para su propio historial interno. Volver a
        // comprimir varios minutos de audio cada vez que eso pasa congelaba el
        // plugin (y a veces el host lo marcaba como "no responde"). Por eso el
        // bloque comprimido se cachea y solo se recalcula cuando el audio crudo
        // realmente cambio (captureRev), no en cada llamada.
        const int64_t len = captureLen.load();
        if (bufferValid.load() && len > 0 && len <= (int64_t) capture.size())
        {
            const uint32_t rev = captureRev.load (std::memory_order_acquire);
            if (cachedCompressedForLen != len || cachedCompressedForRev != rev)
            {
                juce::MemoryOutputStream mo;
                {
                    juce::GZIPCompressorOutputStream gz (mo, 6);
                    gz.write (capture.data(), (size_t) len * sizeof (float));
                }
                cachedCompressedAudio.setSize (0);
                cachedCompressedAudio.append (mo.getData(), mo.getDataSize());
                cachedCompressedForLen = len;
                cachedCompressedForRev = rev;
            }
            state.setProperty ("rawAudioLen", (juce::int64) len, nullptr);
            state.setProperty ("rawAudio", juce::var (cachedCompressedAudio.getData(),
                                                        cachedCompressedAudio.getSize()), nullptr);
        }
        if (auto xml = state.createXml())
            copyXmlToBinary (*xml, dest);
    }

    void setStateInformation (const void* data, int size) override
    {
        std::unique_ptr<juce::XmlElement> xml (getXmlFromBinary (data, size));
        if (xml == nullptr || ! xml->hasTagName (apvts.state.getType()))
            return;
        const auto vt = juce::ValueTree::fromXml (*xml);
        apvts.replaceState (vt);
        capturing.store (false);
        captureArmed.store (false);
        punchArmed.store (false);
        bufferValid.store (false);

        // IMPORTANTE: de aqui en adelante SIEMPRE se deja el procesador en un
        // estado interno consistente (bufferValid/captureLen/cuts entre si),
        // incluso si no hay nada que restaurar. ANTES, si el proyecto todavia
        // no tenia un mapa de ganancias (p.ej. una captura recien hecha, sin
        // haberle dado "Nivelar" aun), la funcion se salia aqui mismo sin
        // restaurar el audio crudo NI resetear 'captureLen' -- quedaba
        // bufferValid=false pero captureLen con el valor VIEJO (>0). Eso
        // hacia que el siguiente "Capturar Audio" tomara la rama de reseteo
        // total de startCapture() (que solo "continua" si bufferValid Y
        // captureLen>0), borrando de verdad una captura que en realidad
        // seguia intacta en memoria. Ahora el audio crudo se restaura
        // independientemente de si ya se habia analizado o no.
        const juce::String s = vt.getProperty ("gmap").toString();
        GainMap m;
        bool haveMap = false;
        if (s.isNotEmpty())
        {
            m.length = (int64_t) (juce::int64) vt.getProperty ("glen", 0);
            for (const auto& tok : juce::StringArray::fromTokens (s, ";", ""))
            {
                const auto kv = juce::StringArray::fromTokens (tok, ":", "");
                if (kv.size() == 2 && m.count < kMaxSections)
                {
                    m.start[m.count] = (int64_t) kv[0].getLargeIntValue();
                    m.gain[m.count]  = (float) kv[1].getDoubleValue();
                    ++m.count;
                }
            }
            if (m.count > 0 && m.length > 0)
            {
                m.minLen = m.length;
                for (int k = 0; k < m.count; ++k)
                {
                    const int64_t e = (k + 1 < m.count) ? m.start[k + 1] : m.length;
                    m.minLen = std::min (m.minLen, e - m.start[k]);
                }
                haveMap = true;
            }
        }

        const int64_t rawLen = (int64_t) (juce::int64) vt.getProperty ("rawAudioLen", 0);
        const bool haveRawProp = vt.hasProperty ("rawAudio") && rawLen > 0 && rawLen <= (int64_t) capture.size();

        if (! haveMap && ! haveRawProp)
        {
            // Nada que restaurar (proyecto nuevo, o sin ninguna captura
            // previa): dejar todo en blanco, de forma consistente.
            captureLen.store (0);
            hasStart.store (false);
            cuts.clear();
            locks.clear();
            useful.clear();
            undoStack.clear();
            redoStack.clear();
            setGainMap (GainMap(), false);
            cutsDirty = false;
            captureSR.store (0.0);
            ++revision;
            return;
        }

        captureLen.store (haveMap ? m.length : rawLen);
        int64_t fallbackStartIfRawFails = 0;
        // Posicion de la captura en el proyecto ('cstart'). Se confia en ella si:
        //  - viene marcada como confiable ('cstartOk', versiones nuevas), o
        //  - es distinta de 0 (las versiones anteriores solo escribian un valor
        //    real distinto de 0), o
        //  - no hay audio crudo guardado (entonces no hay forma de re-ubicarla,
        //    y se usa tal cual, como siempre).
        // Si falta, o es un 0 sin marca con audio crudo guardado, NO se inventa:
        // queda "por ubicar" y se ubica sola en cuanto se reproduce la pista.
        // ANTES se asumia 0 cuando faltaba: el plugin creia que la pista
        // empezaba en el segundo 0 del proyecto, y al exportar salia el audio
        // corrido en el tiempo (se "mochaba" el comienzo) o completamente sin
        // procesar si la pista arrancaba mas adelante en la cancion.
        {
            const bool hasProp = vt.hasProperty ("cstart");
            const int64_t cs   = (int64_t) (juce::int64) vt.getProperty ("cstart", 0);
            const bool marked  = (bool) vt.getProperty ("cstartOk", false);
            const bool trusted = (hasProp && (marked || cs != 0)) || ! haveRawProp;
            captureStartHost.store (trusted ? cs : 0);
            hasStart.store (trusted);
            fallbackStartIfRawFails = hasProp ? cs : 0;
        }
        locState.store (kLocCollecting, std::memory_order_release);
        locFailCount.store (0);
        captureSR.store ((double) vt.getProperty ("csr", 0.0));
        cuts.clear();
        if (haveMap)
            for (int k = 1; k < m.count; ++k)
                cuts.push_back (m.start[k]);
        // Secciones bloqueadas (atenuadas/eliminadas/forzadas): se guardan con
        // el proyecto y se restauran tal cual.
        locks.clear();
        useful.clear();
        for (const auto& tok : juce::StringArray::fromTokens (vt.getProperty ("locks").toString(), ";", ""))
        {
            const auto f = juce::StringArray::fromTokens (tok, ":", "");
            if (f.size() != 4)
                continue;
            Lock L;
            L.s    = (int64_t) f[0].getLargeIntValue();
            L.e    = (int64_t) f[1].getLargeIntValue();
            L.kind = (int8_t) f[2].getIntValue();
            L.gain = (float) f[3].getDoubleValue();
            if (L.e <= L.s || L.kind < kOvFollowPrev || L.kind > kOvErase)
                continue;
            if (L.kind == kOvKeep)
                addUseful (L.s, L.e); // "Mantener" guardado como bloqueo (version anterior): ahora es onda util, sin lineas fijas
            else
                putLock (L);
        }
        for (const auto& tok : juce::StringArray::fromTokens (vt.getProperty ("useful").toString(), ";", ""))
        {
            const auto f = juce::StringArray::fromTokens (tok, ":", "");
            if (f.size() == 2)
                addUseful ((int64_t) f[0].getLargeIntValue(), (int64_t) f[1].getLargeIntValue());
        }
        // Proyectos guardados ANTES de que existieran los bloqueos: se
        // reconocen las secciones que ya estaban eliminadas (ganancia 0) o
        // atenuadas por aislamiento (ganancia = Atenuacion actual) y se
        // bloquean, para que tampoco se pierdan al redividir.
        if (! vt.hasProperty ("locks") && haveMap)
        {
            const float attLin = (float) juce::Decibels::decibelsToGain ((double) isoAttenDbParam->load());
            for (int k = 0; k < m.count; ++k)
            {
                const int64_t s0 = m.start[k];
                const int64_t e0 = (k + 1 < m.count) ? m.start[k + 1] : m.length;
                if (m.gain[k] == 0.0f)
                    putLock ({ s0, e0, kOvErase, 0.0f });
                else if (std::abs (m.gain[k] - attLin) <= 1.0e-6f * std::max (1.0f, attLin) && attLin < 1.0f)
                    putLock ({ s0, e0, kOvAtten, m.gain[k] });
            }
        }
        undoStack.clear();
        redoStack.clear();
        setGainMap (haveMap ? m : GainMap(), haveMap && (bool) vt.getProperty ("analyzed", true));
        cutsDirty = false;

        // Audio crudo: si quedo guardado en el proyecto, se restaura aqui y la
        // captura vuelve a quedar lista para usarse de inmediato - sin esto,
        // tocaba recapturar todo desde cero cada vez que se reabria el
        // proyecto o se recargaba el plugin. Esto pasa SIEMPRE que haya
        // audio guardado, haya o no mapa de ganancias todavia (ver nota de
        // arriba: una captura recien hecha y aun sin "Nivelar" tambien debe
        // sobrevivir a un setStateInformation()).
        if (haveRawProp)
        {
            const auto blobVar = vt.getProperty ("rawAudio");
            if (const auto* mb = blobVar.getBinaryData())
            {
                juce::MemoryInputStream mi (*mb, false);
                juce::GZIPDecompressorInputStream gz (mi);
                const size_t bytesExpected = (size_t) rawLen * sizeof (float);
                const size_t bytesRead = (size_t) gz.read (capture.data(), (int) bytesExpected);
                if (bytesRead == bytesExpected)
                {
                    captureLen.store (rawLen);
                    bufferValid.store (true);
                    // El bloque comprimido que acabamos de leer es valido
                    // para esta misma captura: lo dejamos como cache para
                    // no tener que comprimir de nuevo en el primer
                    // getStateInformation() que llegue despues de cargar.
                    captureRev.fetch_add (1, std::memory_order_acq_rel);
                    cachedCompressedAudio.setSize (0);
                    cachedCompressedAudio.append (mb->getData(), mb->getSize());
                    cachedCompressedForLen = rawLen;
                    cachedCompressedForRev = captureRev.load (std::memory_order_acquire);
                }
            }
        }
        // Si el audio crudo no se pudo leer, no hay nada contra que ubicar la
        // captura: se vuelve al comportamiento de siempre (usar 'cstart' tal
        // cual, o 0) para que al menos el mapa de ganancias se aplique.
        if (! bufferValid.load() && ! hasStart.load())
        {
            captureStartHost.store (fallbackStartIfRawFails);
            hasStart.store (true);
        }
        ++revision;
    }

    juce::AudioProcessorValueTreeState apvts;
    nivel::License license;

private:
    struct AudioPatch
    {
        int64_t start = 0;
        std::vector<float> data;
    };
    struct Snapshot
    {
        std::vector<int64_t> cuts;
        std::vector<Lock>    locks;
        std::vector<std::pair<int64_t, int64_t>> useful;
        GainMap map;
        bool analyzed = false;
        bool dirty = false;
        // Contenido de audio de zonas puntuales (p.ej. justo antes de que
        // "Eliminar" las borrara), para que Deshacer/Rehacer tambien puedan
        // recuperar el audio, no solo cortes/ganancias.
        std::vector<AudioPatch> patches;
    };
    Snapshot makeSnapshot() const
    {
        Snapshot s;
        s.cuts      = cuts;
        s.locks     = locks;
        s.useful    = useful;
        s.map       = getGainMapCopy();
        s.analyzed  = analyzed.load();
        s.dirty     = cutsDirty;
        return s;
    }
    void pushUndo() { pushUndo (makeSnapshot()); }
    void pushUndo (Snapshot snap)
    {
        undoStack.push_back (std::move (snap));
        if ((int) undoStack.size() > kMaxUndoSteps)
            undoStack.erase (undoStack.begin());
        redoStack.clear();
    }
    // Si la snapshot que se va a aplicar (target) trae parches de audio, el
    // estado actual tambien guarda su propio contenido de esas mismas zonas
    // antes de pisarlas, para que la pila contraria pueda devolverlo.
    Snapshot snapshotWithComplementaryPatch (const Snapshot& target) const
    {
        Snapshot cur = makeSnapshot();
        for (const auto& p : target.patches)
        {
            const int64_t st = p.start;
            const int64_t n  = (int64_t) p.data.size();
            if (st >= 0 && n > 0 && st + n <= (int64_t) capture.size())
                cur.patches.push_back ({ st, std::vector<float> (capture.begin() + st, capture.begin() + st + n) });
        }
        return cur;
    }

    void restoreSnapshot (const Snapshot& s)
    {
        cuts   = s.cuts;
        locks  = s.locks;
        useful = s.useful;
        setGainMap (s.map, s.analyzed);
        cutsDirty = s.dirty;
        bool touched = false;
        for (const auto& p : s.patches)
        {
            const int64_t st = p.start;
            const int64_t n  = (int64_t) p.data.size();
            if (st >= 0 && n > 0 && st + n <= (int64_t) capture.size())
            {
                std::copy (p.data.begin(), p.data.end(), capture.begin() + st);
                touched = true;
            }
        }
        if (touched)
            captureRev.fetch_add (1, std::memory_order_relaxed);
        ++revision;
    }

    //--------------------------------------------------------------------------
    // Bloqueos (ver struct Lock)
    const Lock* lockFor (int64_t s, int64_t e) const
    {
        for (const auto& L : locks)
            if (L.s <= s && e <= L.e)
                return &L;
        return nullptr;
    }
    static float lockedGain (const Lock& L, float prevGain)
    {
        switch (L.kind)
        {
            case kOvErase:      return 0.0f;
            case kOvAtten:      return L.gain;
            case kOvFollowPrev: return prevGain;
            default:            return 1.0f; // kOvKeep
        }
    }
    bool isLockEdge (int64_t c) const
    {
        for (const auto& L : locks)
            if (L.s == c || L.e == c)
                return true;
        return false;
    }
    // Agrega un bloqueo; lo que se solape con el se recorta (nunca se enciman).
    void putLock (const Lock& nl)
    {
        if (nl.e <= nl.s)
            return;
        std::vector<Lock> out;
        for (const auto& L : locks)
        {
            if (L.e <= nl.s || L.s >= nl.e)
            {
                out.push_back (L);
                continue;
            }
            if (L.s < nl.s) { Lock a = L; a.e = nl.s; out.push_back (a); }
            if (L.e > nl.e) { Lock c = L; c.s = nl.e; out.push_back (c); }
        }
        out.push_back (nl);
        std::sort (out.begin(), out.end(), [] (const Lock& x, const Lock& y) { return x.s < y.s; });
        locks = std::move (out);
    }
    void removeLocksIn (int64_t s, int64_t e)
    {
        std::vector<Lock> out;
        for (const auto& L : locks)
        {
            if (L.e <= s || L.s >= e)
            {
                out.push_back (L);
                continue;
            }
            if (L.s < s) { Lock a = L; a.e = s; out.push_back (a); }
            if (L.e > e) { Lock c = L; c.s = e; out.push_back (c); }
        }
        locks = std::move (out);
    }
    void moveLockEdge (int64_t from, int64_t to)
    {
        if (from == to)
            return;
        for (auto& L : locks)
        {
            if (L.s == from) L.s = to;
            if (L.e == from) L.e = to;
        }
        locks.erase (std::remove_if (locks.begin(), locks.end(),
                                     [] (const Lock& L) { return L.e <= L.s; }),
                     locks.end());
    }
    // Rangos marcados como ONDA UTIL ("Mantener"): no fijan lineas, solo
    // impiden que Nivelar/Aplicar los aislen/atenuen.
    bool overlapsUseful (int64_t s, int64_t e) const
    {
        for (const auto& u : useful)
            if (u.first < e && s < u.second)
                return true;
        return false;
    }
    void addUseful (int64_t s, int64_t e)
    {
        if (e <= s)
            return;
        useful.push_back ({ s, e });
        std::sort (useful.begin(), useful.end());
        std::vector<std::pair<int64_t, int64_t>> merged;
        for (const auto& u : useful)
        {
            if (! merged.empty() && u.first <= merged.back().second)
                merged.back().second = std::max (merged.back().second, u.second);
            else
                merged.push_back (u);
        }
        useful = std::move (merged);
    }
    void removeUseful (int64_t s, int64_t e)
    {
        std::vector<std::pair<int64_t, int64_t>> out;
        for (const auto& u : useful)
        {
            if (u.second <= s || u.first >= e) { out.push_back (u); continue; }
            if (u.first < s)  out.push_back ({ u.first, s });
            if (u.second > e) out.push_back ({ e, u.second });
        }
        useful = std::move (out);
    }
    // Ajusta al cruce por cero solo los cortes LIBRES (no los bordes de bloqueos).
    void snapFreeCuts()
    {
        for (auto& c : cuts)
            if (! isLockEdge (c))
                c = snapToZeroCrossing (c);
    }
    // Mapa de ganancias para los cortes de hoy: lo bloqueado segun su
    // bloqueo, y el resto HEREDA la ganancia que ya tenia (por la posicion de
    // su pico, inheritedGainFor) - nada vuelve a 1.0 en bloque.
    GainMap buildMapKeepingGains() const
    {
        const GainMap prev = getGainMapCopy();
        const int64_t len = captureLen.load();
        std::vector<int64_t> b;
        b.push_back (0);
        b.insert (b.end(), cuts.begin(), cuts.end());
        b.push_back (len);
        GainMap m;
        m.length = len;
        m.count  = std::min ((int) b.size() - 1, kMaxSections);
        m.minLen = len;
        for (int i = 0; i < m.count; ++i)
        {
            const int64_t s = b[(size_t) i], e = b[(size_t) i + 1];
            m.start[i] = s;
            m.minLen   = std::min (m.minLen, e - s);
            if (const Lock* L = lockFor (s, e))
                m.gain[i] = lockedGain (*L, i > 0 ? m.gain[i - 1] : 1.0f);
            else
                m.gain[i] = inheritedGainFor (prev, capture, s, e, 1.0f);
        }
        return m;
    }

    void timerCallback() override
    {
        runPendingLocate();
    }

    // Hilo de AUDIO: junta un pedazo continuo del audio que entra por la
    // pista (sin silencio) para ubicar la captura. No reserva memoria.
    void feedLocator (const float* in, int n, int64_t hostPos) noexcept
    {
        if (locState.load (std::memory_order_acquire) != kLocCollecting)
            return;
        if (probeFill > 0 && hostPos != probeNextHost)
            probeFill = 0; // el transporte salto: se empieza de nuevo
        if (probeFill == 0)
            probeHostStart = hostPos;
        const int take = std::min (n, kProbeLen - probeFill);
        std::copy (in, in + take, probe.begin() + probeFill);
        probeFill += take;
        probeNextHost = hostPos + take;
        if (probeFill < kProbeLen)
            return;
        probeFill = 0;
        double e = 0.0;
        for (int i = 0; i < kProbeLen; ++i)
            e += (double) probe[(size_t) i] * (double) probe[(size_t) i];
        if (std::sqrt (e / (double) kProbeLen) < 1.0e-3) // casi silencio: no sirve para ubicar
            return;
        locState.store (kLocReady, std::memory_order_release);
    }

    // Hilo de MENSAJES: posicion (dentro de la captura) donde aparece el
    // pedazo, o -1 si no aparece o aparece en mas de un lugar (ambiguo).
    int64_t findProbeInCapture() const
    {
        const int64_t len = std::min<int64_t> (captureLen.load(), (int64_t) capture.size());
        if (len < kProbeLen)
            return -1;
        const float* c = capture.data();
        const float* p = probe.data();
        int a = 0;
        double energy = 0.0;
        for (int i = 0; i < kProbeLen; ++i)
        {
            energy += (double) p[i] * (double) p[i];
            if (std::abs (p[i]) > std::abs (p[a]))
                a = i;
        }
        const float  pa        = p[a];
        const float  anchorTol = 0.01f * std::abs (pa) + 1.0e-6f;
        const double maxErr    = energy * 1.0e-4; // diferencia de -40 dB o menos = mismo audio
        int64_t best = -1, minK = -1, maxK = -1;
        double  bestErr = maxErr;
        for (int64_t k = 0; k + kProbeLen <= len; ++k)
        {
            if (std::abs (c[k + a] - pa) > anchorTol)
                continue;
            double err = 0.0;
            int i = 0;
            for (; i < kProbeLen; ++i)
            {
                const double d = (double) c[k + i] - (double) p[i];
                err += d * d;
                if (err > maxErr)
                    break;
            }
            if (i < kProbeLen)
                continue;
            if (minK < 0) minK = k;
            maxK = k;
            if (best < 0 || err < bestErr)
            {
                best = k;
                bestErr = err;
            }
        }
        // Si el mismo pedazo aparece en dos lugares distintos de la captura
        // (p.ej. un loop copiado y pegado), no se adivina: se espera otro.
        if (best >= 0 && maxK - minK > 64)
            return -1;
        return best;
    }

    void setGainMap (const GainMap& m, bool isAnalyzed)
    {
        {
            const juce::SpinLock::ScopedLockType lock (mapLock);
            sharedMap = m;
            mapVersion.fetch_add (1, std::memory_order_release);
        }
        analyzed.store (isAnalyzed);
    }
    int64_t snapToZeroCrossing (int64_t idx) const
    {
        const int64_t len = captureLen.load();
        const int64_t win = std::max<int64_t> (1, (int64_t) (0.010 * currentSR.load()));
        const float* c = capture.data();
        auto crosses = [c, len] (int64_t i)
        {
            if (i < 0 || i + 1 >= len)
                return false;
            return (c[i] <= 0.0f && c[i + 1] > 0.0f) || (c[i] >= 0.0f && c[i + 1] < 0.0f);
        };
        for (int64_t d = 0; d <= win; ++d)
        {
            if (crosses (idx + d)) return idx + d + 1;
            if (crosses (idx - d)) return idx - d + 1;
        }
        return idx;
    }
    // Ordena los cortes y quita los que quedan demasiado pegados (< 10 ms).
    // Los bordes de bloqueos son FIJOS: siempre quedan, en su posicion exacta,
    // y ningun corte puede quedar por dentro de una seccion bloqueada.
    void normaliseCuts (int64_t len)
    {
        const int64_t minGap = std::max<int64_t> (1, (int64_t) (0.010 * currentSR.load()));
        locks.erase (std::remove_if (locks.begin(), locks.end(),
                                     [len] (const Lock& L) { return L.s >= len || L.e <= L.s; }),
                     locks.end());
        for (auto& L : locks)
            L.e = std::min (L.e, len);
        std::set<int64_t> kept;
        for (const auto& L : locks)
        {
            if (L.s > 0 && L.s < len) kept.insert (L.s);
            if (L.e > 0 && L.e < len) kept.insert (L.e);
        }
        std::vector<int64_t> free;
        for (const auto c : cuts)
        {
            bool inside = false;
            for (const auto& L : locks)
                if (c > L.s && c < L.e) { inside = true; break; }
            if (! inside && kept.count (c) == 0)
                free.push_back (c);
        }
        std::sort (free.begin(), free.end());
        for (const auto c : free)
        {
            if ((int) kept.size() >= kMaxSections - 1)
                break;
            if (c < minGap || len - c < minGap)
                continue;
            auto it = kept.lower_bound (c);
            if (it != kept.end() && *it - c < minGap)
                continue;
            if (it != kept.begin() && c - *std::prev (it) < minGap)
                continue;
            kept.insert (c);
        }
        cuts.assign (kept.begin(), kept.end());
    }

    std::vector<float> capture;
    std::vector<int64_t> cuts;
    std::vector<Lock> locks; // secciones bloqueadas (ver struct Lock), ordenadas y sin encimarse
    std::vector<std::pair<int64_t, int64_t>> useful; // "Mantener": onda util, nunca se aisla (sin lineas fijas)
    bool cutsDirty = false;
    std::vector<Snapshot> undoStack, redoStack;
    std::atomic<bool>     capturing { false };
    std::atomic<bool>     captureArmed { false };
    std::atomic<bool>     bufferValid { false };
    std::atomic<bool>     analyzed { false };
    std::atomic<bool>     hasStart { false };
    std::atomic<bool>     hostPlaying { false };
    std::atomic<int64_t>  captureLen { 0 };
    std::atomic<int64_t>  captureStartHost { 0 };
    std::atomic<int64_t>  seqPos { 0 };
    // Guarda contra micro-saltos en la posicion que reporta el host durante una
    // captura continua (jitter de driver/DAW): -1 = no hay una racha en curso.
    std::atomic<int64_t>  lastCaptureIdx { -1 };
    static constexpr int64_t kJitterGuardSamples = 32;
    // Umbral para distinguir un desfase de arranque/jitter del host (se ignora,
    // se sigue grabando de forma secuencial) de una busqueda real del usuario
    // (si el salto es mayor a esto, si se respeta y se salta en la captura).
    static constexpr double  kSeekGuardSeconds = 0.25;
    // "Regrabar seleccion" (punch-in, al estilo Melodyne): mientras esta
    // armado, el host sigue reproduciendo normal, pero las muestras que caen
    // DENTRO de [punchStart, punchEnd) se van sobreescribiendo con lo que
    // entra por la entrada - el resto de la captura (fuera de ese rango) no se
    // toca para nada.
    std::atomic<bool>     punchArmed { false };
    std::atomic<int64_t>  punchStart { 0 }, punchEnd { 0 };
    std::atomic<int64_t>  punchLastIdx { -1 };
    std::atomic<int64_t>  playheadIdx { kNoPlayhead };
    // Ubicacion automatica de una captura restaurada sin posicion conocida.
    static constexpr int kProbeLen = 4096;
    enum : int { kLocCollecting = 0, kLocReady = 1, kLocCooldown = 2 };
    std::atomic<int>      locState { kLocCollecting };
    std::atomic<int>      locFailCount { 0 };
    int                   locCooldownTicks = 0;          // solo hilo de mensajes
    std::array<float, kProbeLen> probe {};               // lo escribe el audio solo en kLocCollecting
    int                   probeFill = 0;                 // solo hilo de audio
    int64_t               probeHostStart = 0;            // publicado con locState (release/acquire)
    int64_t               probeNextHost = 0;             // solo hilo de audio
    std::atomic<double>   currentSR { 48000.0 };
    std::atomic<double>   captureSR { 0.0 };
    std::atomic<int64_t>  maxCaptureSamples { kDefaultMaxCaptureSamples };
    std::atomic<uint32_t> revision { 0 };
    std::atomic<uint32_t> mapVersion { 0 };

    // Cuenta cada vez que el contenido crudo de 'capture' cambia de verdad
    // (captura nueva, Limpiar, Eliminar, Regrabar seleccion, o al restaurar
    // desde el proyecto). getStateInformation() la usa para saber si puede
    // reusar el bloque comprimido en cache en vez de comprimir de nuevo.
    std::atomic<uint32_t> captureRev { 0 };
    juce::MemoryBlock      cachedCompressedAudio;
    int64_t                cachedCompressedForLen { -1 };
    uint32_t               cachedCompressedForRev { 0xFFFFFFFFu };
    mutable juce::SpinLock mapLock;
    GainMap sharedMap;
    GainMap cachedMap;
    uint32_t cachedVersion = 0;
    std::atomic<float>* targetParam    = nullptr;
    std::atomic<float>* fadeParam      = nullptr;
    std::atomic<float>* zeroCrossParam = nullptr;
    std::atomic<float>* threshParam    = nullptr;
    std::atomic<float>* minSilParam    = nullptr;
    std::atomic<float>* applyParam     = nullptr;
    std::atomic<float>* autoStopParam  = nullptr;
    std::atomic<float>* isoEnableParam  = nullptr;
    std::atomic<float>* isoThreshParam  = nullptr;
    std::atomic<float>* isoAttenParam   = nullptr;
    std::atomic<float>* isoAttenDbParam = nullptr;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (NivelPluginProcessor)
};

//==============================================================================
class WaveformView : public juce::Component,
                     private juce::Timer,
                     private juce::ScrollBar::Listener
{
public:
    explicit WaveformView (NivelPluginProcessor& p) : proc (p)
    {
        viewSpan = proc.getSampleRate() * 2.0;
        addAndMakeVisible (scrollBar);
        scrollBar.setAutoHide (false);
        scrollBar.addListener (this);
        startTimerHz (30);
    }
    ~WaveformView() override
    {
        stopTimer();
        scrollBar.removeListener (this);
    }
    void zoomIn()  { zoomBy (0.5, viewStart + viewSpan * 0.5); }
    void zoomOut() { zoomBy (2.0, viewStart + viewSpan * 0.5); }
    void fitView()
    {
        autoFit   = true;
        viewStart = 0.0;
        viewSpan  = std::max ((double) proc.getCaptureLength(), proc.getSampleRate() * 2.0);
        cacheDirty = true;
        updateScrollBar();
    }
    void setFollow (bool f) { follow = f; }
    // Modo aislamiento: seccion elegida con Alt+click, o -1 si ninguna.
    // Secciones elegidas con Alt+click (varias). Se guardan como POSICIONES
    // en el audio, no como numero de seccion: asi la seleccion sobrevive a
    // redividir o agregar cortes (sigue marcando la seccion que contiene ese
    // punto).
    std::vector<int> getSelectedSections() const
    {
        const auto c = proc.getCuts();
        std::vector<int> ks;
        for (const auto a : selAnchors)
            ks.push_back (sectionOfSample (c, a));
        std::sort (ks.begin(), ks.end());
        ks.erase (std::unique (ks.begin(), ks.end()), ks.end());
        return ks;
    }
    void clearSelectedSection() { selAnchors.clear(); repaint(); }
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff15181c));
        auto bounds = getLocalBounds();
        const auto ruler = bounds.removeFromTop (kRulerH);
        bounds.removeFromBottom (kScrollH);
        const auto area = bounds;
        drawRuler (g, ruler);
        g.setColour (juce::Colour (0xff1b1f25));
        g.fillRect (area);
        g.setColour (juce::Colour (0xff2c323b));
        g.drawHorizontalLine (area.getCentreY(), 0.0f, (float) area.getWidth());
        const int64_t len = proc.getCaptureLength();
        const bool valid  = proc.isBufferValid();
        if (len > 0 && valid && area.getWidth() > 0 && area.getHeight() > 0)
        {
            if (cacheDirty || cache.getWidth() != area.getWidth() || cache.getHeight() != area.getHeight())
                rebuildCache (area.getWidth(), area.getHeight());
            g.drawImageAt (cache, area.getX(), area.getY());
        }
        else
        {
            g.setColour (juce::Colour (0xff7d8794));
            g.setFont (15.0f);
            if (len <= 0)
                g.drawText (T ("Pulsa «Capturar Audio» y reproduce la pista en el DAW"),
                            area, juce::Justification::centred);
            else
                g.drawText (T ("Audio original no guardado en el proyecto: se conservan cortes y ganancias"),
                            area, juce::Justification::centred);
        }
        if (len > 0)
        {
            const auto cutsCopy = proc.getCuts();
            const bool showGains = proc.isAnalyzed() && ! proc.areCutsDirty();
            const auto map = proc.getGainMapCopy();
            std::vector<int64_t> b;
            b.push_back (0);
            b.insert (b.end(), cutsCopy.begin(), cutsCopy.end());
            b.push_back (len);
            if (proc.isIsolationEnabled())
            {
                for (const int k : getSelectedSections())
                {
                    if (k < 0 || k >= (int) b.size() - 1)
                        continue;
                    const float xs = std::max (0.0f, sampleToX ((double) b[(size_t) k]));
                    const float xe = std::min ((float) getWidth(), sampleToX ((double) b[(size_t) k + 1]));
                    if (xe <= xs)
                        continue;
                    g.setColour (juce::Colour (0xffffffff).withAlpha (0.08f));
                    g.fillRect (juce::Rectangle<float> (xs, (float) area.getY(), xe - xs, (float) area.getHeight()));
                    g.setColour (juce::Colour (0xffffffff).withAlpha (0.5f));
                    g.drawRect (juce::Rectangle<float> (xs, (float) area.getY(), xe - xs, (float) area.getHeight()), 1.5f);
                }
            }
            if (showGains && map.count == (int) b.size() - 1)
            {
                g.setFont (12.0f);
                for (int k = 0; k < map.count; ++k)
                {
                    const float xs = std::max (0.0f, sampleToX ((double) b[(size_t) k]));
                    const float xe = std::min ((float) getWidth(), sampleToX ((double) b[(size_t) k + 1]));
                    if (xe - xs < 56.0f)
                        continue;
                    const float db = juce::Decibels::gainToDecibels (map.gain[k]);
                    g.setColour (juce::Colour (0xffffd166));
                    g.drawText ((db >= 0 ? "+" : "") + juce::String (db, 1) + " dB",
                                juce::Rectangle<float> (xs + 6.0f, (float) area.getY() + 2.0f, xe - xs - 8.0f, 14.0f),
                                juce::Justification::centredLeft, false);
                }
            }
            const float xEnd = sampleToX ((double) len);
            if (xEnd >= 0.0f && xEnd <= (float) getWidth())
            {
                g.setColour (juce::Colour (0xff4a5360));
                g.drawVerticalLine ((int) xEnd, (float) area.getY(), (float) area.getBottom());
            }
            for (const auto c : cutsCopy)
            {
                const float x = sampleToX ((double) c);
                if (x < -6.0f || x > (float) getWidth() + 6.0f)
                    continue;
                g.setColour (juce::Colour (0xffff8c42));
                g.drawVerticalLine ((int) x, (float) area.getY(), (float) area.getBottom());
                juce::Path tri;
                tri.addTriangle (x - 5.0f, (float) area.getY(), x + 5.0f, (float) area.getY(),
                                 x, (float) area.getY() + 8.0f);
                g.fillPath (tri);
            }
            if (cursorIdx >= 0)
            {
                const float x = sampleToX ((double) cursorIdx);
                if (x >= 0.0f && x <= (float) getWidth())
                {
                    g.setColour (juce::Colour (0xff7ee787));
                    g.drawVerticalLine ((int) x, (float) ruler.getY(), (float) area.getBottom());
                    juce::Path tri;
                    tri.addTriangle (x - 5.0f, (float) ruler.getY(), x + 5.0f, (float) ruler.getY(),
                                     x, (float) ruler.getBottom());
                    g.fillPath (tri);
                }
            }
            if (proc.isIsolationEnabled())
                drawIsolationOverlay (g, area, b);
        }
        if (bandActive && std::abs (bandX1 - bandX0) >= 4.0f)
        {
            const juce::Rectangle<float> band (std::min (bandX0, bandX1), (float) area.getY(),
                                               std::abs (bandX1 - bandX0), (float) area.getHeight());
            g.setColour (juce::Colour (0xffff8c42).withAlpha (0.15f));
            g.fillRect (band);
            g.setColour (juce::Colour (0xffff8c42).withAlpha (0.8f));
            g.drawRect (band, 1.0f);
        }
        const int64_t ph = proc.getPlayheadIndex();
        if (ph != kNoPlayhead)
        {
            const float x = sampleToX ((double) ph);
            if (x >= 0.0f && x <= (float) getWidth())
            {
                g.setColour (juce::Colours::white.withAlpha (0.9f));
                g.fillRect (x - 0.5f, (float) area.getY(), 1.5f, (float) area.getHeight());
            }
        }
        juce::String status;
        const double sr = std::max (1.0, proc.getSampleRate());
        if (proc.isPunchArmed())
            status = T ("● Regrabando selección… dale Play en el DAW");
        else if (proc.isCapturing())
            status = T ("● Capturando… ") + juce::String ((double) len / sr, 1) + " s";
        else if (proc.needsLocate())
            status = proc.locateFailing()
                ? T ("⚠ No se pudo ubicar esta captura en el proyecto (¿se movió o editó la pista?). Vuelve a capturarla.")
                : T ("⚠ Dale Play a la pista unos segundos para ubicar la captura. No exportes todavía.");
        else if (len > 0)
        {
            status = juce::String ((double) len / sr, 1) + " s  |  " + juce::String (proc.getCuts().size() + 1)
                   + T (" secciones");
            if ((int) proc.getCuts().size() >= kMaxSections - 1)
                status += T (" (máximo - no se pueden agregar más cortes)");
            status += T ("  |  ");
            status += proc.areCutsDirty() ? T ("cortes sin analizar")
                                          : (proc.isAnalyzed() ? T ("analizado") : T ("sin analizar"));
            if (cursorIdx >= 0)
            {
                const double off = proc.isHostStartKnown() ? (double) proc.getCaptureStartHost() / sr : 0.0;
                status += "  |  Cursor: " + formatTime (off + (double) cursorIdx / sr, 3);
            }
        }
        auto tmp = area;
        const auto statusR = tmp.removeFromBottom (18).reduced (6, 0);
        g.setColour ((proc.isCapturing() || proc.isPunchArmed() || proc.needsLocate()) ? juce::Colour (0xffff5c5c) : juce::Colour (0xff9aa4b1));
        g.setFont (12.0f);
        g.drawText (status, statusR, juce::Justification::centredRight, false);
    }
    void resized() override
    {
        auto b = getLocalBounds();
        scrollBar.setBounds (b.removeFromBottom (kScrollH));
        cacheDirty = true;
        updateScrollBar();
    }
    // MOUSE: lo de siempre (arrastrar lineas, desplazar la vista, regla =
    // cursor, doble clic = linea nueva, clic derecho = borrar una linea), mas:
    //  - clic normal (sin Alt, sin arrastrar) en la onda: quita TODAS las
    //    secciones elegidas con Alt+clic;
    //  - clic derecho SOSTENIDO y arrastrado: franja que borra todas las
    //    lineas libres que queden dentro al soltar.
    void mouseDown (const juce::MouseEvent& e) override
    {
        lastDragX = e.x;
        dragCut = -1;
        dragPushed = false;
        draggingCursor = false;
        bandActive = false;
        if (proc.getCaptureLength() <= 0 || ! proc.isBufferValid())
            return;
        // Modo aislamiento: Alt+click selecciona una seccion para forzar su estado
        // (Automatico/Nivelar/Aislar/Mantener) con los botones del editor.
        if (e.mods.isAltDown() && proc.isIsolationEnabled() && e.y >= kRulerH)
        {
            // Alt+click: agrega o quita UNA seccion de la seleccion (se pueden
            // elegir varias). Alt+Shift+click: agrega todas las secciones
            // desde la ultima elegida hasta esta.
            const auto c = proc.getCuts();
            const int64_t len = proc.getCaptureLength();
            const int64_t smp = juce::jlimit ((int64_t) 0, len - 1, (int64_t) xToSample ((float) e.x));
            const int k = sectionOfSample (c, smp);
            if (e.mods.isShiftDown() && ! selAnchors.empty())
            {
                const int k0 = sectionOfSample (c, selAnchors.back());
                for (int j = std::min (k0, k); j <= std::max (k0, k); ++j)
                {
                    const int64_t s0 = (j == 0) ? 0 : c[(size_t) j - 1];
                    const int64_t e0 = (j < (int) c.size()) ? c[(size_t) j] : len;
                    bool have = false;
                    for (const auto a : selAnchors)
                        if (sectionOfSample (c, a) == j) { have = true; break; }
                    if (! have)
                        selAnchors.push_back ((s0 + e0) / 2);
                }
            }
            else
            {
                const auto before = selAnchors.size();
                selAnchors.erase (std::remove_if (selAnchors.begin(), selAnchors.end(),
                                                  [&] (int64_t a) { return sectionOfSample (c, a) == k; }),
                                  selAnchors.end());
                if (selAnchors.size() == before)
                    selAnchors.push_back (smp);
            }
            repaint();
            return;
        }
        if (e.y < kRulerH && ! e.mods.isPopupMenu())
        {
            draggingCursor = true;
            setCursorFromX ((float) e.x);
            return;
        }
        const int k = findCutNear ((float) e.x);
        if (e.mods.isPopupMenu())
        {
            // Se decide al SOLTAR: sin arrastrar = borra esta linea (como
            // siempre); arrastrando = franja de borrado de varias lineas.
            bandActive = true;
            bandX0 = bandX1 = (float) e.x;
            bandCut = k;
            return;
        }
        dragCut = k;
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (bandActive)
        {
            bandX1 = (float) juce::jlimit (0, getWidth(), e.x);
            repaint();
            return;
        }
        if (e.mods.isPopupMenu())
            return;
        if (draggingCursor)
        {
            setCursorFromX ((float) e.x);
            return;
        }
        if (dragCut >= 0)
        {
            if (! dragPushed)
            {
                proc.beginEdit();
                dragPushed = true;
            }
            proc.moveCut (dragCut, (int64_t) xToSample ((float) e.x));
        }
        else
        {
            viewStart -= (double) (e.x - lastDragX) * viewSpan / (double) std::max (1, getWidth());
            lastDragX = e.x;
            autoFit = false;
            clampView();
        }
    }
    void mouseUp (const juce::MouseEvent& e) override
    {
        if (bandActive)
        {
            bandActive = false;
            if (std::abs (bandX1 - bandX0) >= 4.0f)
            {
                const auto a = (int64_t) xToSample (std::min (bandX0, bandX1));
                const auto b = (int64_t) xToSample (std::max (bandX0, bandX1));
                proc.removeCutsInRange (a, b);
            }
            else if (bandCut >= 0)
            {
                proc.removeCut (bandCut);
            }
            bandCut = -1;
            repaint();
            return;
        }
        if (dragCut >= 0 && dragPushed)
            proc.snapCut (dragCut);
        // Clic normal sin arrastrar sobre la onda: quita la seleccion (Alt+clic).
        if (! e.mods.isAltDown() && ! draggingCursor && ! e.mouseWasDraggedSinceMouseDown()
            && e.y >= kRulerH && ! selAnchors.empty())
        {
            selAnchors.clear();
            repaint();
        }
        dragCut = -1;
        dragPushed = false;
        draggingCursor = false;
    }
    void mouseDoubleClick (const juce::MouseEvent& e) override
    {
        if (e.y < kRulerH)
            return;
        if (proc.getCaptureLength() <= 0 || ! proc.isBufferValid())
            return;
        proc.addCut (proc.snapIfEnabled ((int64_t) xToSample ((float) e.x)));
    }
    void mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override
    {
        if (e.mods.isShiftDown())
        {
            viewStart -= (double) w.deltaY * viewSpan * 0.25;
            autoFit = false;
            clampView();
        }
        else
        {
            zoomBy (w.deltaY > 0.0f ? 0.8 : 1.25, (double) xToSample ((float) e.x));
        }
    }
private:
    void scrollBarMoved (juce::ScrollBar*, double newRangeStart) override
    {
        viewStart = newRangeStart;
        autoFit = false;
        cacheDirty = true;
    }
    void updateScrollBar()
    {
        scrollBar.setRangeLimits (0.0, maxSpan());
        scrollBar.setCurrentRange (viewStart, viewSpan, juce::dontSendNotification);
    }
    void setCursorFromX (float x)
    {
        const int64_t len = proc.getCaptureLength();
        cursorIdx = juce::jlimit ((int64_t) 0, len, (int64_t) xToSample (x));
    }
    double xToSample (float x) const
    {
        return viewStart + (double) x * viewSpan / (double) std::max (1, getWidth());
    }
    float sampleToX (double s) const
    {
        return (float) ((s - viewStart) * (double) getWidth() / viewSpan);
    }
    double maxSpan() const
    {
        return std::max ((double) proc.getCaptureLength(), proc.getSampleRate() * 2.0);
    }
    void clampView()
    {
        // FIX ZOOM BUG: minimo 50ms, antes era 32 muestras y se loqueaba en capturas cortas de 10s
        const double minSpan = std::max (2048.0, proc.getSampleRate() * 0.05);
        viewSpan  = juce::jlimit (minSpan, maxSpan(), viewSpan);
        viewStart = juce::jlimit (0.0, std::max (0.0, (double) proc.getCaptureLength() - viewSpan), viewStart);
        cacheDirty = true;
        updateScrollBar();
    }
    void zoomBy (double factor, double anchor)
    {
        const double minSpan = std::max (2048.0, proc.getSampleRate() * 0.05);
        const double newSpan = juce::jlimit (minSpan, maxSpan(), viewSpan * factor);
        const double frac = (anchor - viewStart) / viewSpan;
        viewStart = anchor - frac * newSpan;
        viewSpan  = newSpan;
        autoFit = false;
        clampView();
    }
    int findCutNear (float x) const
    {
        const auto c = proc.getCuts();
        int best = -1;
        float bestD = 7.0f;
        for (int i = 0; i < (int) c.size(); ++i)
        {
            const float d = std::abs (sampleToX ((double) c[(size_t) i]) - x);
            if (d < bestD) { bestD = d; best = i; }
        }
        return best;
    }
    // Indice de seccion (0..cuts.size()) que contiene la muestra bajo x, con los
    // mismos limites {0, cuts..., len} que usan analyze() y el pintado de ganancias.
    // Indice de la seccion (0..cuts.size()) que contiene la muestra 'smp'.
    static int sectionOfSample (const std::vector<int64_t>& c, int64_t smp)
    {
        return (int) (std::upper_bound (c.begin(), c.end(), smp) - c.begin());
    }
    int findSectionAt (float x) const
    {
        const auto c = proc.getCuts();
        const int64_t s = (int64_t) xToSample (x);
        int k = 0;
        for (; k < (int) c.size(); ++k)
            if (s < c[(size_t) k])
                break;
        return k;
    }
    void timerCallback() override
    {
        const auto rev = proc.getRevision();
        const auto len = proc.getCaptureLength();
        const auto fm  = proc.getFadeMs();
        if (len <= 0)
            cursorIdx = -1;
        // La seleccion SI sobrevive a redividir/agregar cortes (son posiciones
        // en el audio); solo se descarta lo que ya quedo fuera de la captura
        // (p.ej. tras "Limpiar").
        selAnchors.erase (std::remove_if (selAnchors.begin(), selAnchors.end(),
                                          [len] (int64_t a) { return a < 0 || a >= len; }),
                          selAnchors.end());
        if (autoFit && len != lastLen)
            fitView();
        if (follow && ! autoFit && proc.isHostPlaying())
        {
            const int64_t ph = proc.getPlayheadIndex();
            if (ph != kNoPlayhead && ph >= 0 && ph <= len
                && ((double) ph < viewStart || (double) ph > viewStart + viewSpan))
            {
                viewStart = (double) ph - viewSpan * 0.1;
                clampView();
            }
        }
        if (rev != lastRev || len != lastLen || fm != lastFade)
        {
            cacheDirty = true;
            lastRev = rev;
            lastLen = len;
            lastFade = fm;
            updateScrollBar();
        }
        repaint();
    }
    void drawRuler (juce::Graphics& g, juce::Rectangle<int> r) const
    {
        g.setColour (juce::Colour (0xff22262c));
        g.fillRect (r);
        const double sr = proc.getSampleRate();
        if (sr <= 0.0 || getWidth() <= 0)
            return;
        const double secPerPx = viewSpan / sr / (double) getWidth();
        static const double steps[] = { 0.005, 0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300 };
        const int nSteps = (int) (sizeof (steps) / sizeof (steps[0]));
        double step = steps[nSteps - 1];
        for (int i = 0; i < nSteps; ++i)
            if (steps[i] / secPerPx >= 70.0) { step = steps[i]; break; }
        const double off = proc.isHostStartKnown() ? (double) proc.getCaptureStartHost() / sr : 0.0;
        const double t0 = off + viewStart / sr;
        const double t1 = off + (viewStart + viewSpan) / sr;
        const int decimals = step < 0.05 ? 3 : (step < 1.0 ? 2 : 0);
        g.setFont (11.0f);
        for (double t = std::ceil (t0 / step) * step; t <= t1; t += step)
        {
            const float x = (float) ((((t - off) * sr) - viewStart) / viewSpan * (double) getWidth());
            g.setColour (juce::Colour (0xff6b7480));
            g.drawVerticalLine ((int) x, (float) r.getBottom() - 6.0f, (float) r.getBottom());
            g.setColour (juce::Colour (0xffaab2bd));
            g.drawText (formatTime (t, decimals), (int) x + 3, r.getY(), 80, r.getHeight(),
                        juce::Justification::centredLeft, false);
        }
    }
    // Modo aislamiento: linea de umbral (estilo "fader" con brillo) + marcadores
    // de las secciones forzadas a mano (Automatico/Nivelar/Aislar/Mantener).
    void drawIsolationOverlay (juce::Graphics& g, juce::Rectangle<int> area, const std::vector<int64_t>& b) const
    {
        const float midY  = (float) area.getY() + (float) area.getHeight() * 0.5f;
        const float scale = (float) area.getHeight() * 0.5f * 0.92f;
        const float threshLin = (float) juce::Decibels::decibelsToGain ((double) proc.getIsolationThreshDb());
        const float y = midY - juce::jlimit (0.0f, 1.0f, threshLin) * scale;
        const float x0 = (float) area.getX() + 6.0f, x1 = (float) area.getRight() - 6.0f;
        if (x1 > x0)
        {
            // Linea delgada (mismo grosor que las lineas de division/cortes) y
            // segmentada, con los segmentos bien juntos uno del otro.
            static const float dash[] = { 3.0f, 2.0f };
            g.setColour (juce::Colour (0xffff5252));
            g.drawDashedLine (juce::Line<float> (x0, y, x1, y), dash, 2, 1.0f);
            const juce::String label = T ("Umbral ") + juce::String (proc.getIsolationThreshDb(), 1) + " dBFS";
            const juce::Font labelFont (11.0f);
            g.setFont (labelFont);
            const int lw = juce::GlyphArrangement::getStringWidthInt (labelFont, label) + 14;
            juce::Rectangle<float> pill (x1 - (float) lw, y - 18.0f, (float) lw, 15.0f);
            g.setColour (juce::Colour (0xff1a0f12));
            g.fillRoundedRectangle (pill, 7.0f);
            g.setColour (juce::Colour (0xffff5252));
            g.drawRoundedRectangle (pill, 7.0f, 1.0f);
            g.setColour (juce::Colour (0xffffb3a0));
            g.drawText (label, pill.toNearestInt(), juce::Justification::centred, false);
        }

        const auto ov = proc.getSectionOverrides();
        for (int k = 0; k + 1 < (int) b.size() && k < (int) ov.size(); ++k)
        {
            if (ov[(size_t) k] == kOvAuto)
                continue;
            const float xs = std::max ((float) area.getX(), sampleToX ((double) b[(size_t) k]));
            const float xe = std::min ((float) area.getRight(), sampleToX ((double) b[(size_t) k + 1]));
            if (xe - xs < 10.0f)
                continue;
            const float cx = (xs + xe) * 0.5f;
            // Punto de color = seccion BLOQUEADA: azul Igual al anterior, gris
            // Mantener, rojo atenuada, rojo oscuro eliminada.
            const int8_t st = ov[(size_t) k];
            const juce::Colour c = st == kOvFollowPrev ? juce::Colour (0xff4cc9f0)
                                 : st == kOvAtten      ? juce::Colour (0xffff5252)
                                 : st == kOvErase      ? juce::Colour (0xff8b1e1e)
                                                       : juce::Colour (0xffb0b6bf); // kOvKeep
            g.setColour (c);
            g.fillEllipse (cx - 4.0f, (float) area.getY() + 4.0f, 8.0f, 8.0f);
            g.setColour (juce::Colour (0xff15181c));
            g.drawEllipse (cx - 4.0f, (float) area.getY() + 4.0f, 8.0f, 8.0f, 1.0f);
        }
    }
    void rebuildCache (int w, int h)
    {
        cache = juce::Image (juce::Image::ARGB, std::max (1, w), std::max (1, h), true);
        juce::Graphics g (cache);
        const auto& cap = proc.getCapture();
        const int64_t len = proc.getCaptureLength();
        const auto map = proc.getGainMapCopy();
        const bool analyzed = map.count > 0;
        const int64_t fade = std::min<int64_t> (
            map.minLen,
            (int64_t) std::llround ((double) proc.getFadeMs() * 0.001 * proc.getSampleRate()));
        const double spp = viewSpan / (double) w;
        const float mid   = (float) h * 0.5f;
        const float scale = mid * 0.92f;
        for (int x = 0; x < w; ++x)
        {
            const int64_t s0 = (int64_t) std::floor (viewStart + (double) x * spp);
            int64_t s1 = (int64_t) std::floor (viewStart + (double) (x + 1) * spp);
            if (s1 <= s0) s1 = s0 + 1;
            if (s0 >= len) break;
            if (s0 < 0) continue;
            if (s1 > len) s1 = len;
            // Recorrer TODAS las muestras de la columna (no un muestreo salteado):
            // un salteo podia esconder un pico real (una transiente angosta caia
            // justo entre dos puntos revisados), mostrando la onda mas baja de lo
            // que en verdad es, y eso ya no coincidia con el pico real que usa
            // analyze() para decidir si una seccion queda por encima o por debajo
            // del umbral de aislamiento.
            float mn = cap[(size_t) s0], mx = mn;
            for (int64_t j = s0; j < s1; ++j)
            {
                const float v = cap[(size_t) j];
                mn = std::min (mn, v);
                mx = std::max (mx, v);
            }
            if (analyzed)
            {
                const float top = mid - juce::jlimit (-1.0f, 1.0f, mx) * scale;
                const float bot = mid - juce::jlimit (-1.0f, 1.0f, mn) * scale;
                g.setColour (juce::Colour (0xff3b4350));
                g.fillRect ((float) x, top, 1.0f, std::max (1.0f, bot - top));
            }
            const float gain = analyzed ? gainAt (map, (s0 + s1) / 2, fade) : 1.0f;
            const float top = mid - juce::jlimit (-1.0f, 1.0f, mx * gain) * scale;
            const float bot = mid - juce::jlimit (-1.0f, 1.0f, mn * gain) * scale;
            g.setColour (analyzed ? juce::Colour (0xff4cc9f0) : juce::Colour (0xff9fb3c8));
            g.fillRect ((float) x, top, 1.0f, std::max (1.0f, bot - top));
        }
        cacheDirty = false;
    }
    NivelPluginProcessor& proc;
    juce::ScrollBar scrollBar { false };
    juce::Image cache;
    bool cacheDirty = true;
    bool autoFit = true;
    bool follow = true;
    double viewStart = 0.0;
    double viewSpan  = 96000.0;
    int lastDragX = 0;
    int dragCut = -1;
    bool dragPushed = false;
    bool draggingCursor = false;
    int64_t cursorIdx = -1;
    std::vector<int64_t> selAnchors; // secciones elegidas (Alt+click), como posiciones en el audio
    bool  bandActive = false;        // clic derecho sostenido: franja para borrar varias lineas
    float bandX0 = 0.0f, bandX1 = 0.0f;
    int   bandCut = -1;
    uint32_t lastRev = 0xffffffffu;
    int64_t  lastLen = -1;
    float    lastFade = -1.0f;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (WaveformView)
};

class ConfirmOverlay : public juce::Component
{
public:
    ConfirmOverlay()
    {
        yesBtn.setButtonText (T ("Sí, limpiar"));
        noBtn.setButtonText ("Cancelar");
        addAndMakeVisible (yesBtn);
        addAndMakeVisible (noBtn);
        yesBtn.onClick = [this] { setVisible (false); if (onYes) onYes(); };
        noBtn.onClick  = [this] { setVisible (false); };
    }
    std::function<void()> onYes;
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colours::black.withAlpha (0.6f));
        auto box = boxBounds();
        g.setColour (juce::Colour (0xff252a31));
        g.fillRoundedRectangle (box.toFloat(), 8.0f);
        g.setColour (juce::Colour (0xff4a5360));
        g.drawRoundedRectangle (box.toFloat(), 8.0f, 1.0f);
        auto title = box.removeFromTop (46);
        g.setColour (juce::Colours::white);
        g.setFont (18.0f);
        g.drawText (T ("¿Estás seguro?"), title, juce::Justification::centred);
        box.removeFromBottom (44);
        g.setColour (juce::Colour (0xffaab2bd));
        g.setFont (13.0f);
        g.drawFittedText (T ("Se borrarán la captura, los cortes y el análisis.\nEsta acción no se puede deshacer."),
                          box.reduced (14, 0), juce::Justification::centred, 3);
    }
    void resized() override
    {
        auto box = boxBounds();
        auto btns = box.removeFromBottom (44).reduced (16, 8);
        yesBtn.setBounds (btns.removeFromLeft (btns.getWidth() / 2 - 6));
        btns.removeFromLeft (12);
        noBtn.setBounds (btns);
    }
    void mouseDown (const juce::MouseEvent&) override {}
private:
    juce::Rectangle<int> boxBounds() const
    {
        return juce::Rectangle<int> (0, 0, 340, 150).withCentre (getLocalBounds().getCentre());
    }
    juce::TextButton yesBtn, noBtn;
};

class NivelPluginEditor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    using SliderAtt = juce::AudioProcessorValueTreeState::SliderAttachment;
    using ButtonAtt = juce::AudioProcessorValueTreeState::ButtonAttachment;
    explicit NivelPluginEditor (NivelPluginProcessor& p)
        : juce::AudioProcessorEditor (&p), proc (p), wave (p), licenseBox (p.license)
    {
        setLookAndFeel (&lnf);
        lnf.setColourScheme (juce::LookAndFeel_V4::getMidnightColourScheme());
        // Botones principales - idioma se actualiza en updateLanguage()
        captureBtn.setButtonText (T ("Capturar Audio"));
        analyzeBtn.setButtonText (T ("Nivelar"));
        splitBtn.setButtonText (T ("Dividir Automáticamente"));
        clearBtn.setButtonText ("Limpiar");
        undoBtn.setButtonText ("Deshacer");
        redoBtn.setButtonText ("Rehacer");
        zoomOutBtn.setButtonText ("Zoom -");
        zoomInBtn.setButtonText ("Zoom +");
        fitBtn.setButtonText ("Ajustar");
        langBtn.setButtonText ("ES | EN");
        infoBtn.setButtonText ("?");
        licenseBtn.setButtonText ("Activar");
        for (auto* b : { &captureBtn, &analyzeBtn, &splitBtn, &clearBtn, &undoBtn, &redoBtn,
                         &zoomOutBtn, &zoomInBtn, &fitBtn, &langBtn, &infoBtn, &licenseBtn })
            addAndMakeVisible (*b);
        // OJO: applyBtn, zeroBtn, followBtn ya NO se muestran - siempre ON por dentro.
        // "Detener captura al parar el host" tampoco se muestra mas (no se le encontro
        // funcion util), pero el parametro "autostop" sigue existiendo por dentro con
        // su valor por defecto (true), asi que el comportamiento de pausar/seguir el
        // host no cambia.
        auto setupSlider = [this] (juce::Slider& s, const juce::String& suffix)
        {
            s.setSliderStyle (juce::Slider::LinearHorizontal);
            s.setTextBoxStyle (juce::Slider::TextBoxRight, false, 78, 20);
            s.setTextValueSuffix (suffix);
            addAndMakeVisible (s);
        };
        auto setupLabel = [this] (juce::Label& l, const juce::String& text)
        {
            l.setText (text, juce::dontSendNotification);
            l.setJustificationType (juce::Justification::centredLeft);
            addAndMakeVisible (l);
        };
        setupSlider (targetSlider, " dBFS");
        setupSlider (fadeSlider,   " ms");
        setupSlider (threshSlider, " dBFS");
        setupSlider (minSilSlider, " ms");
        setupLabel (targetLabel, "Nivel objetivo");
        setupLabel (fadeLabel,   "Crossfade");
        setupLabel (threshLabel, "Umbral silencio");
        setupLabel (minSilLabel, T ("Sensibilidad"));
        // Modo aislamiento: checkbox + umbral + Dejar igual/Atenuar + atenuacion, todo en una fila nueva
        isoEnableBtn.setButtonText (T ("Modo aislamiento"));
        addAndMakeVisible (isoEnableBtn);
        setupSlider (isoThreshSlider, " dBFS");
        isoThreshSlider.setNumDecimalPlacesToDisplay (1); // antes solo permitia enteros
        // Atenuacion ya no es un slider (no debe quedar ninguna barra ni manija):
        // es una casilla de texto simple, editable, en numeros negativos (ej. -10),
        // sin sufijo ni puntos suspensivos - solo el numero que el usuario escriba.
        isoAttenDbEditor.setEditable (false, true, false);
        isoAttenDbEditor.setJustificationType (juce::Justification::centred);
        isoAttenDbEditor.setColour (juce::Label::backgroundColourId, juce::Colour (0xff2a2e35));
        isoAttenDbEditor.setColour (juce::Label::outlineColourId, juce::Colour (0xff3a3f47));
        isoAttenDbEditor.setColour (juce::Label::textColourId, juce::Colours::white);
        const auto isoAttenDbRange = proc.apvts.getParameterRange ("isoattendb");
        isoAttenDbEditor.onTextChange = [this, isoAttenDbRange]
        {
            const float v = isoAttenDbEditor.getText().getFloatValue();
            if (auto* param = proc.apvts.getParameter ("isoattendb"))
            {
                const float clamped = isoAttenDbRange.snapToLegalValue (v);
                param->beginChangeGesture();
                param->setValueNotifyingHost (isoAttenDbRange.convertTo0to1 (clamped));
                param->endChangeGesture();
            }
        };
        isoAttenDbEditor.setText (juce::String (proc.apvts.getRawParameterValue ("isoattendb")->load(), 1),
                                  juce::dontSendNotification);
        addAndMakeVisible (isoAttenDbEditor);
        setupLabel (isoThreshLabel, T ("Umbral"));
        setupLabel (isoAttenDbLabel, T ("Atenuación"));
        // El chulito va pegado a la etiqueta "Atenuación" y no lleva texto propio
        // (ya no es un boton "Atenuar" aparte) - ese chulito es lo que activa la
        // casilla editable y el boton "Aplicar".
        isoAttenBtn.setButtonText ({});
        isoKeepBtn.setButtonText (T ("Dejar igual"));
        isoApplyBtn.setButtonText (T ("Aplicar"));
        addAndMakeVisible (isoAttenBtn);
        addAndMakeVisible (isoKeepBtn);
        addAndMakeVisible (isoApplyBtn);
        forceFollowPrevBtn.setButtonText (T ("Igual al anterior"));
        forceKeepBtn.setButtonText (T ("Mantener"));
        eraseSectionBtn.setButtonText (T ("Eliminar"));
        punchRecaptureBtn.setButtonText (T ("Regrabar selección"));
        for (auto* b : { &forceFollowPrevBtn, &forceKeepBtn, &eraseSectionBtn, &punchRecaptureBtn })
            addAndMakeVisible (*b);
        addAndMakeVisible (wave);
        targetAtt   = std::make_unique<SliderAtt> (proc.apvts, "target",    targetSlider);
        fadeAtt     = std::make_unique<SliderAtt> (proc.apvts, "fade",      fadeSlider);
        threshAtt   = std::make_unique<SliderAtt> (proc.apvts, "silthresh", threshSlider);
        minSilAtt   = std::make_unique<SliderAtt> (proc.apvts, "minsil",    minSilSlider);
        // Attachments de los botones ocultos ya no se crean para no mostrarlos, pero el parametro queda en true
        isoEnableAtt    = std::make_unique<ButtonAtt> (proc.apvts, "isoenable",  isoEnableBtn);
        isoThreshAtt    = std::make_unique<SliderAtt> (proc.apvts, "isothresh",  isoThreshSlider);
        // Atenuar (chulito) / Dejar igual (boton) son condicionantes: el chulito
        // esta atado de una al parametro, y "Dejar igual" simplemente lo apaga.
        isoAttenAtt = std::make_unique<ButtonAtt> (proc.apvts, "isoatten", isoAttenBtn);
        isoKeepBtn.onClick = [this]
        {
            if (auto* param = proc.apvts.getParameter ("isoatten"))
            {
                param->beginChangeGesture(); param->setValueNotifyingHost (0.0f); param->endChangeGesture();
            }
        };
        isoApplyBtn.onClick = [this] { proc.applyIsolationAttenuation(); };
        // Estos botones actuan sobre TODAS las secciones elegidas (Alt+click).
        forceFollowPrevBtn.onClick = [this] { proc.forceSections (wave.getSelectedSections(), kOvFollowPrev); };
        forceKeepBtn.onClick       = [this] { proc.forceSections (wave.getSelectedSections(), kOvKeep); };
        eraseSectionBtn.onClick    = [this] { proc.eraseSections (wave.getSelectedSections()); };
        punchRecaptureBtn.onClick  = [this]
        {
            if (proc.isPunchArmed())
            {
                proc.cancelPunchRecapture();
                return;
            }
            // Regrabar: las secciones elegidas tienen que ir seguidas (un solo
            // tramo continuo), para no regrabar sin querer lo que quede en medio.
            const auto sel = wave.getSelectedSections();
            if (isContiguous (sel))
                proc.armPunchRecapture (sel.front(), sel.back());
        };
        captureBtn.onClick = [this]
        {
            proc.startCapture();
            wave.fitView();
        };
        analyzeBtn.onClick = [this] { proc.analyze(); };
        splitBtn.onClick   = [this] { proc.autoSplit(); };
        undoBtn.onClick    = [this] { proc.undo(); };
        redoBtn.onClick    = [this] { proc.redo(); };
        zoomInBtn.onClick  = [this] { wave.zoomIn(); };
        zoomOutBtn.onClick = [this] { wave.zoomOut(); };
        fitBtn.onClick     = [this] { wave.fitView(); };
        langBtn.onClick = [this] { isEnglish = ! isEnglish; updateLanguage(); };
        infoBtn.onClick = [this]
        {
            juce::AlertWindow::showMessageBoxAsync (juce::AlertWindow::InfoIcon,
                "NIVEL - Acerca de",
                "Idea original de Carlos O. Figueroa G., 2026-2, V1.1",
                "OK");
        };
        licenseBtn.onClick = [this]
        {
            licenseBox.refresh();
            licenseBox.setVisible (true);
            licenseBox.toFront (false);
        };
        clearBtn.onClick = [this]
        {
            if (proc.getCaptureLength() > 0 || proc.isAnalyzed())
            {
                confirm.setVisible (true);
                confirm.toFront (false);
            }
            else
            {
                proc.clearAll();
                wave.fitView();
            }
        };
        confirm.onYes = [this]
        {
            proc.clearAll();
            wave.fitView();
        };
        addChildComponent (confirm);
        addChildComponent (licenseBox);
        setResizable (true, true);
        setResizeLimits (560, 360, 2400, 1200);
        setSize (800, 458);
        updateLanguage();
        startTimerHz (10);

        if (! proc.license.isActivated())
        {
            licenseBox.refresh();
            licenseBox.setVisible (true);
            licenseBox.toFront (false);
        }
    }
    ~NivelPluginEditor() override
    {
        stopTimer();
        setLookAndFeel (nullptr);
    }
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff101317));

        // Icono tipo "medidor de nivel": barras de altura variable, azul
        // celeste. Dibujado por codigo (sin imagenes externas) para que
        // compile igual en cualquier maquina.
        const float barHeights[] = { 7.0f, 13.0f, 19.0f, 13.0f, 7.0f };
        const float barW = 3.0f, gapW = 2.5f, baseY = 25.0f, iconX = 10.0f;
        g.setColour (juce::Colour (0xff38bdf8));
        for (int i = 0; i < 5; ++i)
        {
            const float h = barHeights[(size_t) i];
            const float x = iconX + (float) i * (barW + gapW);
            g.fillRoundedRectangle (x, baseY - h, barW, h, 1.2f);
        }

        // Titulo NIVEL arriba, con subtitulo TrackMono debajo en azul celeste
        const float textX = iconX + 5.0f * (barW + gapW) + 8.0f;
        g.setColour (juce::Colours::white);
        g.setFont (juce::Font (21.0f, juce::Font::bold));
        g.drawText ("NIVEL", (int) textX, 0, 160, 24, juce::Justification::centredLeft, false);
        g.setColour (juce::Colour (0xff38bdf8));
        g.setFont (juce::Font (11.0f, juce::Font::italic));
        g.drawText ("TrackMono", (int) textX + 1, 22, 160, 14, juce::Justification::centredLeft, false);
    }
    void resized() override
    {
        auto r = getLocalBounds().reduced (8);
        auto topBar = r.removeFromTop (36); r.removeFromTop (2);
        // Top bar: NIVEL a la izquierda, licencia | ES|EN | ? a la derecha
        infoBtn.setBounds (topBar.removeFromRight (28));
        topBar.removeFromRight (6);
        langBtn.setBounds (topBar.removeFromRight (70));
        topBar.removeFromRight (6);
        licenseBtn.setBounds (topBar.removeFromRight (90));
        auto row1 = r.removeFromTop (28);  r.removeFromTop (4);
        auto row2 = r.removeFromTop (24);  r.removeFromTop (4);
        auto row3 = r.removeFromTop (24);  r.removeFromTop (4);
        auto row4 = r.removeFromTop (24);  r.removeFromTop (6);
        layoutRow (row1, { { &captureBtn, 1.3f }, { &analyzeBtn, 0.9f }, { &splitBtn, 1.8f },
                           { &clearBtn, 0.9f }, { &undoBtn, 1.0f }, { &redoBtn, 1.0f } }, 6);
        {
            auto left = row2.removeFromLeft (row2.getWidth() / 2 - 6);
            row2.removeFromLeft (12);
            placeLabelled (left, targetLabel, targetSlider, 100);
            placeLabelled (row2, fadeLabel, fadeSlider, 100);
        }
        {
            const int half = (row3.getWidth() - 12) / 2;
            auto a = row3.removeFromLeft (half); row3.removeFromLeft (12);
            placeLabelled (a, threshLabel, threshSlider, 100);
            placeLabelled (row3, minSilLabel, minSilSlider, 100);
        }
        // Tamano fijo y compacto (como antes de quitar "Detener captura al parar
        // el host"), en vez de estirarse a ocupar todo el ancho libre que quedo.
        {
            zoomOutBtn.setBounds (row4.removeFromLeft (130));
            row4.removeFromLeft (6);
            zoomInBtn.setBounds (row4.removeFromLeft (130));
            row4.removeFromLeft (6);
            fitBtn.setBounds (row4.removeFromLeft (150));
        }
        auto row5 = r.removeFromTop (24); r.removeFromTop (4);
        auto row6 = r.removeFromTop (24); r.removeFromTop (6);
        {
            const int gap = 10;
            auto cell = row5.removeFromLeft (140);
            isoEnableBtn.setBounds (cell);
            row5.removeFromLeft (gap);
            // La barra del umbral se redujo a la mitad (ya con el checkbox de
            // "Modo aislamiento" activo, el nombre "Umbral" se entiende solo).
            auto threshArea = row5.removeFromLeft (190);
            placeLabelled (threshArea, isoThreshLabel, isoThreshSlider, 50);
            row5.removeFromLeft (gap);
            isoKeepBtn.setBounds (row5.removeFromLeft (80));
            row5.removeFromLeft (gap);
            // El chulito va ANTES de la etiqueta "Atenuación" (es lo que activa la
            // casilla editable y "Aplicar"), no un boton "Atenuar" aparte. Espacios
            // parejos (8px) dentro de este grupito para que no se vea apretado.
            isoAttenBtn.setBounds (row5.removeFromLeft (30));
            row5.removeFromLeft (8);
            isoAttenDbLabel.setBounds (row5.removeFromLeft (80));
            row5.removeFromLeft (8);
            isoAttenDbEditor.setBounds (row5.removeFromLeft (60));
            row5.removeFromLeft (gap);
            isoApplyBtn.setBounds (row5.removeFromLeft (80));
        }
        {
            // Botones de accion sobre la seccion seleccionada (Alt+click):
            // forzar nivel, borrar y regrabar - chicos y centrados.
            const int w = 110, w2 = 140, gap = 10;
            const int totalW = w * 2 + w2 * 2 + gap * 3;
            auto centred = row6.withSizeKeepingCentre (totalW, row6.getHeight());
            forceFollowPrevBtn.setBounds (centred.removeFromLeft (w));
            centred.removeFromLeft (gap);
            forceKeepBtn.setBounds (centred.removeFromLeft (w));
            centred.removeFromLeft (gap);
            eraseSectionBtn.setBounds (centred.removeFromLeft (w2));
            centred.removeFromLeft (gap);
            punchRecaptureBtn.setBounds (centred.removeFromLeft (w2));
        }
        wave.setBounds (r);
        confirm.setBounds (getLocalBounds());
        licenseBox.setBounds (getLocalBounds());
    }
private:
    void updateLanguage()
    {
        // Guarda si esta grabando para no perder el texto de Capturar
        const bool capturing = proc.isCapturing();
        const bool armed = proc.isArmed();
        if (isEnglish)
        {
            langBtn.setButtonText ("EN | ES");
            if (! capturing && ! armed && proc.getCaptureLength() <= 0)
                captureBtn.setButtonText ("Capture Audio");
            analyzeBtn.setButtonText ("Level");
            splitBtn.setButtonText ("Split Automatically");
            clearBtn.setButtonText ("Clear");
            undoBtn.setButtonText ("Undo");
            redoBtn.setButtonText ("Redo");
            fitBtn.setButtonText ("Fit");
            targetLabel.setText ("Target Level", juce::dontSendNotification);
            fadeLabel.setText ("Crossfade", juce::dontSendNotification);
            threshLabel.setText ("Silence Threshold", juce::dontSendNotification);
            minSilLabel.setText ("Sensitivity", juce::dontSendNotification);
            isoEnableBtn.setButtonText ("Isolation Mode");
            isoThreshLabel.setText ("Threshold", juce::dontSendNotification);
            isoAttenDbLabel.setText ("Attenuation", juce::dontSendNotification);
            isoAttenBtn.setButtonText ({}); // checkbox sits right next to "Attenuation", no text of its own
            isoKeepBtn.setButtonText ("Keep as-is");
            isoApplyBtn.setButtonText ("Apply");
            forceFollowPrevBtn.setButtonText ("Same as previous");
            forceKeepBtn.setButtonText ("Keep");
            eraseSectionBtn.setButtonText ("Erase");
            punchRecaptureBtn.setButtonText (proc.isPunchArmed() ? "Cancel re-record" : "Re-record selection");
        }
        else
        {
            langBtn.setButtonText ("ES | EN");
            if (! capturing && ! armed && proc.getCaptureLength() <= 0)
                captureBtn.setButtonText (T ("Capturar Audio"));
            analyzeBtn.setButtonText (T ("Nivelar"));
            splitBtn.setButtonText (T ("Dividir Automáticamente"));
            clearBtn.setButtonText ("Limpiar");
            undoBtn.setButtonText ("Deshacer");
            redoBtn.setButtonText ("Rehacer");
            fitBtn.setButtonText ("Ajustar");
            targetLabel.setText ("Nivel objetivo", juce::dontSendNotification);
            fadeLabel.setText ("Crossfade", juce::dontSendNotification);
            threshLabel.setText ("Umbral silencio", juce::dontSendNotification);
            minSilLabel.setText (T ("Sensibilidad"), juce::dontSendNotification);
            isoEnableBtn.setButtonText (T ("Modo aislamiento"));
            isoThreshLabel.setText (T ("Umbral"), juce::dontSendNotification);
            isoAttenDbLabel.setText (T ("Atenuación"), juce::dontSendNotification);
            isoAttenBtn.setButtonText ({}); // el chulito va pegado a "Atenuación", sin texto propio
            isoKeepBtn.setButtonText (T ("Dejar igual"));
            isoApplyBtn.setButtonText (T ("Aplicar"));
            forceFollowPrevBtn.setButtonText (T ("Igual al anterior"));
            forceKeepBtn.setButtonText (T ("Mantener"));
            eraseSectionBtn.setButtonText (T ("Eliminar"));
            punchRecaptureBtn.setButtonText (proc.isPunchArmed() ? T ("Cancelar regrabación") : T ("Regrabar selección"));
        }
    }
    static bool isContiguous (const std::vector<int>& ks)
    {
        if (ks.empty())
            return false;
        for (size_t i = 1; i < ks.size(); ++i)
            if (ks[i] != ks[i - 1] + 1)
                return false;
        return true;
    }
    static void layoutRow (juce::Rectangle<int> row,
                           std::initializer_list<std::pair<juce::Component*, float>> items,
                           int gap)
    {
        float total = 0.0f;
        for (const auto& it : items)
            total += it.second;
        const float avail = (float) (row.getWidth() - gap * ((int) items.size() - 1));
        for (const auto& it : items)
        {
            const int w = juce::roundToInt (avail * it.second / total);
            it.first->setBounds (row.removeFromLeft (w));
            row.removeFromLeft (gap);
        }
    }
    static void placeLabelled (juce::Rectangle<int> cell, juce::Label& l, juce::Slider& s, int labelW)
    {
        l.setBounds (cell.removeFromLeft (labelW));
        s.setBounds (cell);
    }
    void timerCallback() override
    {
        const bool capturing = proc.isCapturing();
        const bool armed = proc.isArmed();
        const bool activated = proc.license.isActivated();
        proc.license.persistLastSeenIfNeeded();
        licenseBtn.setButtonText (activated ? T ("Activado ✓") : T ("Activar"));
        licenseBtn.setColour (juce::TextButton::buttonColourId,
                              activated ? juce::Colour (0xff2e7d32) : juce::Colour (0xff9b2226));
        juce::String txt;
        if (capturing)
            txt = isEnglish ? T ("● Recording... (Space to pause)") : T ("● Grabando... (Espacio para pausar)");
        else if (armed)
            txt = isEnglish ? T ("● Armed - Press Play (Space)") : T ("● Armado - Dale Play (Espacio)");
        else if (proc.getCaptureLength() > 0)
            txt = isEnglish ? T ("● Continue Capture") : T ("● Continuar Captura");
        else
            txt = isEnglish ? "Capture Audio" : T ("Capturar Audio");
        if (captureBtn.getButtonText() != txt)
            captureBtn.setButtonText (txt);
        captureBtn.setColour (juce::TextButton::buttonColourId,
                              (capturing || armed) ? juce::Colour (0xff9b2226)
                                        : lnf.findColour (juce::TextButton::buttonColourId));
        const bool hasData = proc.isBufferValid() && proc.getCaptureLength() > 0;
        captureBtn.setEnabled (activated);
        analyzeBtn.setEnabled (hasData && activated);
        splitBtn.setEnabled (hasData && activated);
        undoBtn.setEnabled (proc.canUndo() && activated);
        redoBtn.setEnabled (proc.canRedo() && activated);

        // Modo aislamiento: resalta cual de los 2 botones Atenuar/Dejar igual esta
        // activo, y los botones de forzar seccion (activos solo si hay una
        // seccion elegida con Alt+click)
        const auto highlight = [this] (juce::TextButton& b, bool on)
        {
            b.setColour (juce::TextButton::buttonColourId,
                         on ? juce::Colour (0xff3a7bd5) : lnf.findColour (juce::TextButton::buttonColourId));
        };
        const bool attenMode = proc.apvts.getRawParameterValue ("isoatten")->load() > 0.5f;
        highlight (isoKeepBtn, ! attenMode);
        // Refresca la casilla de Atenuacion desde el parametro (automatizacion,
        // carga de proyecto), pero nunca mientras el usuario la esta escribiendo.
        if (! isoAttenDbEditor.isBeingEdited())
        {
            const juce::String cur = juce::String (proc.apvts.getRawParameterValue ("isoattendb")->load(), 1);
            if (isoAttenDbEditor.getText() != cur)
                isoAttenDbEditor.setText (cur, juce::dontSendNotification);
        }
        const auto sel      = wave.getSelectedSections();
        const bool isoOn    = proc.isIsolationEnabled();
        const bool canForce = ! sel.empty() && isoOn && activated;
        for (auto* b : { &forceFollowPrevBtn, &forceKeepBtn })
            b->setEnabled (canForce);
        isoApplyBtn.setEnabled (isoOn && hasData && activated);
        const auto ov  = proc.getSectionOverrides();
        // Resaltado = TODAS las elegidas estan en ese estado (otro clic las suelta).
        auto allAre = [&] (int8_t st)
        {
            if (sel.empty())
                return false;
            for (const int k : sel)
                if (k < 0 || k >= (int) ov.size() || ov[(size_t) k] != st)
                    return false;
            return true;
        };
        highlight (forceFollowPrevBtn, allAre (kOvFollowPrev));
        highlight (forceKeepBtn,       allAre (kOvKeep));
        // "Eliminar" solo necesita una seccion elegida (no depende de haber
        // nivelado/aislado nada). "Regrabar seleccion" ademas se puede CANCELAR
        // en cualquier momento, asi que queda habilitado mientras esta armada
        // aunque en ese instante ya no haya una seccion seleccionada.
        eraseSectionBtn.setEnabled (canForce);
        punchRecaptureBtn.setEnabled (((canForce && isContiguous (sel)) || proc.isPunchArmed())
                                      && ! proc.isCapturing() && ! proc.isArmed());
        highlight (punchRecaptureBtn, proc.isPunchArmed());
        {
            const juce::String txt = proc.isPunchArmed()
                ? (isEnglish ? T ("Cancel re-record") : T ("Cancelar regrabación"))
                : (isEnglish ? T ("Re-record selection") : T ("Regrabar selección"));
            if (punchRecaptureBtn.getButtonText() != txt)
                punchRecaptureBtn.setButtonText (txt);
        }
        if (! isoOn && ! sel.empty())
            wave.clearSelectedSection();
    }
    juce::LookAndFeel_V4 lnf;
    NivelPluginProcessor& proc;
    juce::TextButton captureBtn, analyzeBtn, splitBtn, clearBtn, undoBtn, redoBtn,
                     zoomOutBtn, zoomInBtn, fitBtn, langBtn, infoBtn, licenseBtn;
    // Estos existen pero ya NO se muestran: siempre ON por dentro
    juce::ToggleButton applyBtn, zeroBtn, followBtn;
    juce::Slider targetSlider, fadeSlider, threshSlider, minSilSlider;
    juce::Label targetLabel, fadeLabel, threshLabel, minSilLabel;
    // Modo aislamiento (opcional, fila nueva - no se toco nada del layout anterior)
    juce::ToggleButton isoEnableBtn;
    juce::Slider isoThreshSlider;
    juce::Label  isoAttenDbEditor; // casilla editable simple (sin barra), en numeros negativos
    juce::Label isoThreshLabel, isoAttenDbLabel;
    juce::ToggleButton isoAttenBtn; // chulito "Atenuar" (condicionado con "Dejar igual")
    juce::TextButton isoKeepBtn, isoApplyBtn;
    juce::TextButton forceFollowPrevBtn, forceKeepBtn;
    juce::TextButton eraseSectionBtn, punchRecaptureBtn;
    WaveformView wave;
    ConfirmOverlay confirm;
    nivel::LicenseDialogComponent licenseBox;
    bool isEnglish = false;
    std::unique_ptr<SliderAtt> targetAtt, fadeAtt, threshAtt, minSilAtt;
    std::unique_ptr<ButtonAtt> isoEnableAtt, isoAttenAtt;
    std::unique_ptr<SliderAtt> isoThreshAtt;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (NivelPluginEditor)
};

juce::AudioProcessorEditor* NivelPluginProcessor::createEditor()
{
    return new NivelPluginEditor (*this);
}
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new NivelPluginProcessor();
}
