// =====================================================================================
//  PEPELUS GRINDER · decodificador de Windows (Media Foundation)
//  YouTube da el audio en .m4a (AAC). JUCE no lo abre en Windows, pero Windows sí:
//  esto lo convierte a float sin necesitar ffmpeg. En Mac lo hace CoreAudio (JUCE).
// =====================================================================================
#ifdef _WIN32
#ifndef NOMINMAX
 #define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <vector>
#include <cstring>

namespace
{
    template <class T> struct Com
    {
        T* p = nullptr;
        ~Com() { if (p) p->Release(); }
        T** operator&() { return &p; }
        T* operator->() const { return p; }
        explicit operator bool() const { return p != nullptr; }
    };
}

// devuelve muestras intercaladas en float
bool grinderDecodeWithMediaFoundation (const wchar_t* path, std::vector<float>& out, int& channels, double& sampleRate, double maxSeconds)
{
    out.clear(); channels = 0; sampleRate = 0;
    const HRESULT co = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
    const bool coOwned = SUCCEEDED (co);
    bool ok = false;
    if (SUCCEEDED (MFStartup (MF_VERSION, MFSTARTUP_LITE)))
    {
        {
            Com<IMFSourceReader> rd;
            if (SUCCEEDED (MFCreateSourceReaderFromURL (path, nullptr, &rd)))
            {
                rd->SetStreamSelection ((DWORD) MF_SOURCE_READER_ALL_STREAMS, FALSE);
                rd->SetStreamSelection ((DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
                Com<IMFMediaType> want;
                if (SUCCEEDED (MFCreateMediaType (&want)))
                {
                    want->SetGUID (MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                    want->SetGUID (MF_MT_SUBTYPE, MFAudioFormat_Float);
                    if (SUCCEEDED (rd->SetCurrentMediaType ((DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, want.p)))
                    {
                        Com<IMFMediaType> cur;
                        if (SUCCEEDED (rd->GetCurrentMediaType ((DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)))
                        {
                            UINT32 ch = 0, sr = 0;
                            cur->GetUINT32 (MF_MT_AUDIO_NUM_CHANNELS, &ch);
                            cur->GetUINT32 (MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
                            if (ch > 0 && sr > 0)
                            {
                                channels = (int) ch; sampleRate = (double) sr;
                                const size_t maxVals = (size_t) (maxSeconds * sr) * ch;
                                out.reserve ((size_t) sr * ch * 60);
                                for (;;)
                                {
                                    DWORD flags = 0; Com<IMFSample> s;
                                    if (FAILED (rd->ReadSample ((DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &s))) break;
                                    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
                                    if (! s) continue;
                                    Com<IMFMediaBuffer> b;
                                    if (FAILED (s->ConvertToContiguousBuffer (&b))) break;
                                    BYTE* data = nullptr; DWORD len = 0;
                                    if (SUCCEEDED (b->Lock (&data, nullptr, &len)))
                                    {
                                        const size_t n = len / sizeof (float), old = out.size();
                                        out.resize (old + n);
                                        std::memcpy (out.data() + old, data, n * sizeof (float));
                                        b->Unlock();
                                    }
                                    if (out.size() >= maxVals) { out.resize (maxVals); break; }
                                }
                                out.resize (out.size() - out.size() % ch);
                                ok = ! out.empty();
                            }
                        }
                    }
                }
            }
        }
        MFShutdown();
    }
    if (coOwned) CoUninitialize();
    return ok;
}
#endif
