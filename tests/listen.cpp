// Records what one program plays, as Windows hears it, and nothing of other programs.
// usage: listen <process id> <seconds> <file>    writes 16-bit stereo at 48 kHz, no header
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace {

// From Windows' audioclientactivationparams.h, which MSYS2 does not have.
struct ActivationParams {
    int type;             // 1: what a process plays
    DWORD process;
    int mode;             // 0: that process and its children
};

void check(HRESULT hr, const char* what) {
    if (SUCCEEDED(hr)) return;
    std::printf("listen: %s failed: 0x%08lX\n", what, static_cast<unsigned long>(hr));
    std::exit(1);
}

struct Done : IActivateAudioInterfaceCompletionHandler, IAgileObject {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    virtual ~Done() = default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        *out = nullptr;
        if (id == __uuidof(IUnknown) || id == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        else if (id == __uuidof(IAgileObject)) *out = static_cast<IAgileObject*>(this);
        return *out ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }   // lives on the stack of main
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(event);
        return S_OK;
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "CoInitializeEx");
    using Activate = HRESULT(STDAPICALLTYPE*)(LPCWSTR, REFIID, PROPVARIANT*, IActivateAudioInterfaceCompletionHandler*,
                                             IActivateAudioInterfaceAsyncOperation**);
    const auto activate = reinterpret_cast<Activate>(reinterpret_cast<void*>(
        GetProcAddress(LoadLibraryW(L"mmdevapi.dll"), "ActivateAudioInterfaceAsync")));
    if (!activate) return 1;

    ActivationParams params{1, DWORD(std::atoi(argv[1])), 0};
    PROPVARIANT v{};
    v.vt = VT_BLOB;
    v.blob.cbSize = sizeof params;
    v.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    Done done;
    IActivateAudioInterfaceAsyncOperation* op = nullptr;
    check(activate(L"VAD\\Process_Loopback", __uuidof(IAudioClient), &v, &done, &op), "activating");
    WaitForSingleObject(done.event, 10000);
    HRESULT result = E_FAIL;
    IUnknown* unknown = nullptr;
    check(op->GetActivateResult(&result, &unknown), "GetActivateResult");
    check(result, "activation");
    IAudioClient* client = nullptr;
    check(unknown->QueryInterface(__uuidof(IAudioClient), reinterpret_cast<void**>(&client)), "IAudioClient");

    WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                             2000000, 0, &format, nullptr), "Initialize");
    HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    check(client->SetEventHandle(ready), "SetEventHandle");
    IAudioCaptureClient* capture = nullptr;
    check(client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&capture)), "GetService");
    std::vector<int16_t> sound;
    check(client->Start(), "Start");
    std::printf("listening\n");
    std::fflush(stdout);
    for (const ULONGLONG end = GetTickCount64() + ULONGLONG(std::atof(argv[2]) * 1000); GetTickCount64() < end;) {
        WaitForSingleObject(ready, 50);
        BYTE* data;
        UINT32 frames;
        DWORD flags;
        while (capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr) == S_OK) {
            const int16_t* s = reinterpret_cast<const int16_t*>(data);
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) sound.resize(sound.size() + frames * 2);
            else sound.insert(sound.end(), s, s + frames * 2);
            capture->ReleaseBuffer(frames);
        }
    }
    client->Stop();
    std::FILE* f = std::fopen(argv[3], "wb");
    if (!f || std::fwrite(sound.data(), 2, sound.size(), f) != sound.size()) return 1;
    std::fclose(f);
    return 0;
}
