// =====================================================================================
//  PEPELUS GRINDER · motor (sin JUCE, C++ puro para poder probarlo fuera del DAW)
//  - analiza BPM y tonalidad de un audio
//  - corta / pitchea / invierte / fades / normaliza el trozo elegido
//  - saca la forma de onda para la interfaz
// =====================================================================================
#pragma once
#include <vector>
#include <complex>
#include <cmath>
#include <algorithm>
#include <string>
#include <numeric>

namespace grinder
{
constexpr double kPi = 3.14159265358979323846;

// ------------------------------------------------------------------ FFT radix-2 en sitio
inline void fft (std::vector<std::complex<float>>& a)
{
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i)
    {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap (a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double ang = -2.0 * kPi / (double) len;
        const std::complex<float> wl ((float) std::cos (ang), (float) std::sin (ang));
        for (size_t i = 0; i < n; i += len)
        {
            std::complex<float> w (1.f, 0.f);
            for (size_t k = 0; k < len / 2; ++k)
            {
                auto u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v; a[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

// ------------------------------------------------------------------ utilidades
// mezcla a mono y baja la frecuencia (con un filtro paso bajo sencillo antes) para analizar rápido
inline std::vector<float> toMonoLowRate (const std::vector<const float*>& ch, int n, double sr, double targetSr, double& outSr)
{
    std::vector<float> mono ((size_t) std::max (0, n));
    const float g = ch.empty() ? 0.f : 1.f / (float) ch.size();
    for (int i = 0; i < n; ++i) { float s = 0; for (auto* c : ch) s += c[i]; mono[(size_t) i] = s * g; }
    if (sr <= targetSr * 1.01) { outSr = sr; return mono; }
    // dos pasadas de paso bajo de 1 polo hacia delante y atrás (≈ 4 polos, fase cero)
    const double fc = targetSr * 0.42;
    const float a = (float) std::exp (-2.0 * kPi * fc / sr);
    for (int pass = 0; pass < 2; ++pass)
    {
        float z = 0; for (auto& x : mono) { z = x + a * (z - x); x = z; }
        z = 0; for (auto it = mono.rbegin(); it != mono.rend(); ++it) { z = *it + a * (z - *it); *it = z; }
    }
    const double step = sr / targetSr;
    const int m = (int) std::floor ((n - 1) / step);
    std::vector<float> out ((size_t) std::max (0, m));
    for (int i = 0; i < m; ++i)
    {
        const double p = i * step; const int k = (int) p; const float f = (float) (p - k);
        out[(size_t) i] = mono[(size_t) k] * (1 - f) + mono[(size_t) std::min (k + 1, n - 1)] * f;
    }
    outSr = targetSr;
    return out;
}

// ------------------------------------------------------------------ resultado del análisis
struct Analysis
{
    double bpm = 0;          // tempo principal
    double bpmConf = 0;      // 0..1
    int keyPc = -1;          // 0 = C ... 11 = B
    bool minor = false;
    double keyConf = 0;      // 0..1
};

inline const char* pcName (int pc)
{
    static const char* n[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    return n[((pc % 12) + 12) % 12];
}
inline std::string keyName (int pc, bool minor) { return pc < 0 ? std::string ("--") : std::string (pcName (pc)) + (minor ? " min" : " maj"); }
inline std::string camelot (int pc, bool minor)
{
    if (pc < 0) return "--";
    static const int mi[] = { 5, 12, 7, 2, 9, 4, 11, 6, 1, 8, 3, 10 };
    static const int ma[] = { 8, 3, 10, 5, 12, 7, 2, 9, 4, 11, 6, 1 };
    return std::to_string (minor ? mi[pc % 12] : ma[pc % 12]) + (minor ? "A" : "B");
}
inline std::string relativeKey (int pc, bool minor)
{
    if (pc < 0) return "--";
    return minor ? keyName ((pc + 3) % 12, false) : keyName ((pc + 9) % 12, true);
}

// ------------------------------------------------------------------ BPM
// envolvente de ataques (flujo espectral) + autocorrelación + peine para afinar decimales
inline void analyseTempo (const std::vector<float>& x, double sr, Analysis& r)
{
    const int N = 1024, hop = 128;
    if ((int) x.size() < N * 8) return;
    const double fps = sr / hop;
    const int frames = ((int) x.size() - N) / hop;
    std::vector<float> win (N); for (int i = 0; i < N; ++i) win[(size_t) i] = 0.5f - 0.5f * (float) std::cos (2 * kPi * i / (N - 1));
    std::vector<std::complex<float>> buf (N);
    const int bins = N / 2;
    std::vector<float> prev (bins, 0.f), cur (bins), onset ((size_t) frames, 0.f);
    for (int f = 0; f < frames; ++f)
    {
        const float* p = x.data() + (size_t) f * hop;
        for (int i = 0; i < N; ++i) buf[(size_t) i] = { p[i] * win[(size_t) i], 0.f };
        fft (buf);
        float flux = 0;
        for (int b = 1; b < bins; ++b)
        {
            cur[(size_t) b] = std::log1p (100.f * std::abs (buf[(size_t) b]));
            flux += std::max (0.f, cur[(size_t) b] - prev[(size_t) b]);
        }
        onset[(size_t) f] = f == 0 ? 0.f : flux;
        std::swap (prev, cur);
    }
    // quitar la media local y quedarse con lo positivo
    {
        const int w = (int) (fps * 0.4);
        std::vector<double> cs ((size_t) frames + 1, 0.0);
        for (int i = 0; i < frames; ++i) cs[(size_t) i + 1] = cs[(size_t) i] + onset[(size_t) i];
        std::vector<float> o2 ((size_t) frames);
        for (int i = 0; i < frames; ++i)
        {
            const int a = std::max (0, i - w), b = std::min (frames, i + w + 1);
            o2[(size_t) i] = std::max (0.f, onset[(size_t) i] - (float) ((cs[(size_t) b] - cs[(size_t) a]) / (b - a)));
        }
        onset.swap (o2);
    }
    const double mean = std::accumulate (onset.begin(), onset.end(), 0.0) / frames;
    for (auto& o : onset) o -= (float) mean;

    // autocorrelación hasta 16 periodos del tempo más lento (sirve para afinar los decimales)
    const int maxLag = std::min (frames - 2, (int) (fps * 60.0 / 55.0 * 16.0) + 4);
    if (maxLag < (int) (fps * 2)) return;
    std::vector<double> ac ((size_t) maxLag + 2, 0.0);
    for (int l = 0; l <= maxLag + 1; ++l)
    {
        double s = 0; for (int t = 0; t + l < frames; ++t) s += (double) onset[(size_t) t] * onset[(size_t) t + l];
        ac[(size_t) l] = s / (frames - l);
    }
    if (ac[0] <= 0) return;
    auto acAt = [&] (double lag)
    {
        if (lag < 0 || lag >= maxLag) return 0.0;
        const int k = (int) lag; const double f = lag - k;
        return ac[(size_t) k] * (1 - f) + ac[(size_t) k + 1] * f;
    };
    // puntuación gruesa: el pulso, sus múltiplos binarios (compás) y su subdivisión a corcheas.
    // Solo potencias de 2 -> no se confunde con los ritmos sincopados (3-3-2) del trap / reggaetón.
    auto coarse = [&] (double bpm)
    {
        const double lag = fps * 60.0 / bpm;
        return acAt (lag) + 0.5 * acAt (lag * 2) + 0.25 * acAt (lag * 4) + 0.5 * acAt (lag * 0.5);
    };
    // afinado: peine largo (hasta 16 pulsos) -> decimales fiables
    auto fineScore = [&] (double bpm)
    {
        const double lag = fps * 60.0 / bpm;
        double s = 0; int used = 0;
        for (int k = 1; k <= 16 && lag * k < maxLag; ++k) { s += acAt (lag * k); ++used; }
        return used > 0 ? s / used : 0.0;
    };
    double best = 0, bestScore = -1e30;
    std::vector<double> sc;
    for (double b = 60; b <= 200.0001; b += 0.25)
    {
        const double prior = std::exp (-0.5 * std::pow (std::log2 (b / 125.0) / 0.9, 2.0));
        const double s = coarse (b) * (0.55 + 0.45 * prior);
        sc.push_back (s);
        if (s > bestScore) { bestScore = s; best = b; }
    }
    // en música urbana un tempo lento casi siempre se cuenta al doble (trap a 140 y no a 70)
    if (best < 88.0 && coarse (best * 2.0) > 0.55 * coarse (best)) best *= 2.0;
    double fine = best, fs = -1e30;
    for (double b = best - 0.6; b <= best + 0.6; b += 0.002)
    {
        const double s = fineScore (b);
        if (s > fs) { fs = s; fine = b; }
    }
    r.bpm = fine;
    const double m = std::accumulate (sc.begin(), sc.end(), 0.0) / (double) sc.size();
    std::vector<double> sorted (sc); std::sort (sorted.begin(), sorted.end());
    const double med = sorted[sorted.size() / 2];
    r.bpmConf = bestScore > 0 ? std::clamp ((bestScore - std::max (m, med)) / bestScore, 0.0, 1.0) : 0.0;
}

// ------------------------------------------------------------------ tonalidad
// croma (12 notas) acumulado + perfiles de tonalidad (correlación de Pearson)
inline void analyseKey (const std::vector<float>& x, double sr, Analysis& r)
{
    const int N = 8192, hop = 4096;
    if ((int) x.size() < N * 2) return;
    const int frames = ((int) x.size() - N) / hop;
    std::vector<float> win (N); for (int i = 0; i < N; ++i) win[(size_t) i] = 0.5f - 0.5f * (float) std::cos (2 * kPi * i / (N - 1));
    // a qué nota cae cada bin (con peso según lo cerca que esté de la nota exacta)
    const int bins = N / 2;
    std::vector<int> pcOf ((size_t) bins, -1); std::vector<float> wOf ((size_t) bins, 0.f);
    for (int b = 1; b < bins; ++b)
    {
        const double f = b * sr / N;
        if (f < 60.0 || f > 2000.0) continue;
        const double midi = 69.0 + 12.0 * std::log2 (f / 440.0);
        const double near = std::round (midi), d = std::abs (midi - near);
        if (d > 0.4) continue;
        pcOf[(size_t) b] = (((int) near % 12) + 12) % 12;
        wOf[(size_t) b] = (float) std::pow (std::cos (d * kPi), 2.0);
    }
    std::vector<std::complex<float>> buf (N);
    std::vector<double> chroma (12, 0.0);
    std::vector<float> mag ((size_t) bins);
    for (int f = 0; f < frames; ++f)
    {
        const float* p = x.data() + (size_t) f * hop;
        double energy = 0;
        for (int i = 0; i < N; ++i) { buf[(size_t) i] = { p[i] * win[(size_t) i], 0.f }; energy += p[i] * p[i]; }
        if (energy / N < 1e-7) continue;   // silencio
        fft (buf);
        for (int b = 0; b < bins; ++b) mag[(size_t) b] = std::abs (buf[(size_t) b]);
        // quedarse solo con picos espectrales (las notas), no con el ruido de la batería
        double c[12] = {};
        for (int b = 2; b < bins - 2; ++b)
        {
            if (pcOf[(size_t) b] < 0) continue;
            const float m = mag[(size_t) b];
            if (m < mag[(size_t) b - 1] || m < mag[(size_t) b + 1] || m < mag[(size_t) b - 2] || m < mag[(size_t) b + 2]) continue;
            c[pcOf[(size_t) b]] += std::sqrt ((double) m) * wOf[(size_t) b];
        }
        double mx = 0; for (double v : c) mx = std::max (mx, v);
        if (mx <= 0) continue;
        for (int k = 0; k < 12; ++k) chroma[(size_t) k] += c[k] / mx;
    }
    // perfiles (Temperley / Krumhansl mezclados: funcionan bien con música urbana y electrónica)
    static const double maj[] = { 6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88 };
    static const double mnr[] = { 6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17 };
    auto pearson = [] (const double* a, const std::vector<double>& b, int rot)
    {
        double ma = 0, mb = 0; for (int i = 0; i < 12; ++i) { ma += a[i]; mb += b[(size_t) ((i + rot) % 12)]; }
        ma /= 12; mb /= 12;
        double num = 0, da = 0, db = 0;
        for (int i = 0; i < 12; ++i)
        {
            const double x = a[i] - ma, y = b[(size_t) ((i + rot) % 12)] - mb;
            num += x * y; da += x * x; db += y * y;
        }
        return (da > 0 && db > 0) ? num / std::sqrt (da * db) : 0.0;
    };
    double best = -2, second = -2; int bestPc = -1; bool bestMin = false;
    for (int pc = 0; pc < 12; ++pc)
        for (int m = 0; m < 2; ++m)
        {
            const double s = pearson (m ? mnr : maj, chroma, pc);
            if (s > best) { second = best; best = s; bestPc = pc; bestMin = m == 1; }
            else if (s > second) second = s;
        }
    if (bestPc < 0 || best <= 0) return;
    r.keyPc = bestPc; r.minor = bestMin;
    r.keyConf = std::clamp ((best - second) * 6.0 + best * 0.35, 0.0, 1.0);
}

inline Analysis analyse (const std::vector<const float*>& ch, int n, double sr)
{
    Analysis r;
    double asr = sr;
    auto mono = toMonoLowRate (ch, n, sr, 11025.0, asr);
    analyseTempo (mono, asr, r);
    analyseKey (mono, asr, r);
    return r;
}

// ------------------------------------------------------------------ edición del sample
struct EditParams
{
    double start = 0, end = 1;   // trozo elegido (0..1 del total)
    double semis = 0;            // pitch tipo vinilo (cambia también la velocidad)
    double gainDb = 0;
    bool reverse = false, fadeIn = false, fadeOut = false, normalize = false;
};

// devuelve el trozo ya procesado (estéreo). Mismo sample rate que la fuente.
inline void render (const std::vector<const float*>& src, int n, const EditParams& p,
                    std::vector<float>& outL, std::vector<float>& outR)
{
    outL.clear(); outR.clear();
    if (n <= 0 || src.empty()) return;
    const float* L = src[0]; const float* R = src.size() > 1 ? src[1] : src[0];
    int a = (int) std::floor (std::clamp (std::min (p.start, p.end), 0.0, 1.0) * n);
    int b = (int) std::ceil (std::clamp (std::max (p.start, p.end), 0.0, 1.0) * n);
    a = std::clamp (a, 0, n - 1); b = std::clamp (b, a + 1, n);
    const int len = b - a;
    // pitch / velocidad: leer más rápido o más lento (interpolación cúbica de Hermite)
    const double rate = std::pow (2.0, p.semis / 12.0);
    const int outN = std::max (1, (int) std::floor ((len - 1) / rate));
    outL.resize ((size_t) outN); outR.resize ((size_t) outN);
    auto at = [&] (const float* c, int i) { return c[a + std::clamp (i, 0, len - 1)]; };
    auto herm = [&] (const float* c, double pos)
    {
        const int i = (int) pos; const float t = (float) (pos - i);
        const float y0 = at (c, i - 1), y1 = at (c, i), y2 = at (c, i + 1), y3 = at (c, i + 2);
        const float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2.f * y2 - 0.5f * y3, c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
        return ((c3 * t + c2) * t + c1) * t + y1;
    };
    if (std::abs (rate - 1.0) < 1e-6)
        for (int i = 0; i < outN; ++i) { outL[(size_t) i] = at (L, i); outR[(size_t) i] = at (R, i); }
    else
        for (int i = 0; i < outN; ++i) { const double pos = i * rate; outL[(size_t) i] = herm (L, pos); outR[(size_t) i] = herm (R, pos); }

    if (p.reverse) { std::reverse (outL.begin(), outL.end()); std::reverse (outR.begin(), outR.end()); }

    // fades: los "largos" son el 15 % del trozo (máx. 3 s); siempre hay uno mini para que no haga clic
    auto applyFade = [&] (int fl, bool in)
    {
        fl = std::min (fl, outN);
        for (int i = 0; i < fl; ++i)
        {
            const float g = (float) std::sin (0.5 * kPi * (double) i / fl);
            const size_t k = in ? (size_t) i : (size_t) (outN - 1 - i);
            outL[k] *= g * g; outR[k] *= g * g;
        }
    };
    const int longFade = std::min ((int) (outN * 0.15), (int) (44100 * 3));
    applyFade (p.fadeIn ? longFade : 96, true);
    applyFade (p.fadeOut ? longFade : 96, false);

    float g = (float) std::pow (10.0, p.gainDb / 20.0);
    if (p.normalize)
    {
        float pk = 0; for (int i = 0; i < outN; ++i) pk = std::max ({ pk, std::abs (outL[(size_t) i]), std::abs (outR[(size_t) i]) });
        if (pk > 1e-6f) g *= 0.966f / pk;   // -0,3 dB
    }
    if (std::abs (g - 1.f) > 1e-6f) for (int i = 0; i < outN; ++i) { outL[(size_t) i] *= g; outR[(size_t) i] *= g; }
}

// ------------------------------------------------------------------ forma de onda (picos) para dibujar
inline std::vector<float> peaks (const std::vector<const float*>& ch, int n, int cols)
{
    std::vector<float> out ((size_t) cols, 0.f);
    if (n <= 0 || ch.empty()) return out;
    for (int c = 0; c < cols; ++c)
    {
        const int a = (int) ((long long) n * c / cols), b = std::max (a + 1, (int) ((long long) n * (c + 1) / cols));
        float pk = 0;
        const int step = std::max (1, (b - a) / 256);   // no hace falta mirar cada muestra
        for (int i = a; i < b && i < n; i += step) for (auto* p : ch) pk = std::max (pk, std::abs (p[i]));
        out[(size_t) c] = pk;
    }
    return out;
}
} // namespace grinder
