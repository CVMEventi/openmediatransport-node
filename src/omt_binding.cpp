#include <napi.h>

#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifdef __linux__
#include <dlfcn.h>
#endif

#include "libomt.h"

namespace {

// ============================================================
// Native handles
//
// JS holds a Holder inside a Napi::External. Background work holds its own
// shared_ptr to the handle, so destroy() (which drops the JS reference) never
// frees a sender or receiver that a worker thread is still using: the native
// object is destroyed when the last user lets go. libomt requires this: no
// other thread may be inside an omt_send_ or omt_receive_ call on an
// instance while it is destroyed.
// ============================================================

struct SendHandle;  // defined with the send queue below

struct ReceiveHandle {
    explicit ReceiveHandle(omt_receive_t* p) : ptr(p) {}
    ~ReceiveHandle() { omt_receive_destroy(ptr); }
    ReceiveHandle(const ReceiveHandle&) = delete;
    ReceiveHandle& operator=(const ReceiveHandle&) = delete;

    omt_receive_t* ptr;
};

template <typename H>
struct Holder {
    std::shared_ptr<H> handle;
};

template <typename H>
Napi::Value Wrap(Napi::Env env, std::shared_ptr<H> handle) {
    auto* holder = new Holder<H>{std::move(handle)};
    return Napi::External<Holder<H>>::New(env, holder,
        [](Napi::Env, Holder<H>* h) { delete h; });
}

template <typename H>
Holder<H>* HolderArg(const Napi::CallbackInfo& info) {
    if (info.Length() < 1 || !info[0].IsExternal())
        throw Napi::TypeError::New(info.Env(), "Expected a native instance");
    return info[0].As<Napi::External<Holder<H>>>().Data();
}

template <typename H>
std::shared_ptr<H> HandleArg(const Napi::CallbackInfo& info, const char* what) {
    auto handle = HolderArg<H>(info)->handle;
    if (!handle) throw Napi::Error::New(info.Env(), std::string(what) + " has been destroyed");
    return handle;
}

// ============================================================
// Argument helpers
// ============================================================

[[noreturn]] void ThrowType(Napi::Env env, const std::string& message) {
    throw Napi::TypeError::New(env, message);
}

[[noreturn]] void ThrowRange(Napi::Env env, const std::string& message) {
    throw Napi::RangeError::New(env, message);
}

int32_t IntArg(const Napi::CallbackInfo& info, size_t index, const char* name) {
    if (info.Length() <= index || !info[index].IsNumber())
        ThrowType(info.Env(), std::string(name) + " must be a number");
    return info[index].As<Napi::Number>().Int32Value();
}

std::string StringArg(const Napi::CallbackInfo& info, size_t index, const char* name) {
    if (info.Length() <= index || !info[index].IsString())
        ThrowType(info.Env(), std::string(name) + " must be a string");
    return info[index].As<Napi::String>().Utf8Value();
}

Napi::Object ObjectArg(const Napi::CallbackInfo& info, size_t index, const char* name) {
    if (info.Length() <= index || !info[index].IsObject())
        ThrowType(info.Env(), std::string(name) + " must be an object");
    return info[index].As<Napi::Object>();
}

bool Present(const Napi::Value& v) { return !v.IsUndefined() && !v.IsNull(); }

int32_t OptInt(Napi::Object obj, const char* key, int32_t fallback) {
    Napi::Value v = obj.Get(key);
    if (!Present(v)) return fallback;
    if (!v.IsNumber()) ThrowType(obj.Env(), std::string("frame.") + key + " must be a number");
    return v.As<Napi::Number>().Int32Value();
}

// Pointer and length of a Buffer, TypedArray, DataView or ArrayBuffer.
bool BytesOf(Napi::Value v, uint8_t*& data, size_t& length) {
    if (v.IsTypedArray()) {
        auto ta = v.As<Napi::TypedArray>();
        data = static_cast<uint8_t*>(ta.ArrayBuffer().Data()) + ta.ByteOffset();
        length = ta.ByteLength();
        return true;
    }
    if (v.IsDataView()) {
        auto dv = v.As<Napi::DataView>();
        data = static_cast<uint8_t*>(dv.ArrayBuffer().Data()) + dv.ByteOffset();
        length = dv.ByteLength();
        return true;
    }
    if (v.IsArrayBuffer()) {
        auto ab = v.As<Napi::ArrayBuffer>();
        data = static_cast<uint8_t*>(ab.Data());
        length = ab.ByteLength();
        return true;
    }
    return false;
}

std::string NullTerminatedString(const void* data, int length) {
    if (!data || length <= 0) return {};
    const char* s = static_cast<const char*>(data);
    return std::string(s, strnlen(s, static_cast<size_t>(length)));
}

// ============================================================
// Outgoing frames
// ============================================================

// An OMTMediaFrame built from a JS object, plus whatever keeps its memory
// valid until libomt has consumed it, possibly on another thread.
struct OutgoingFrame {
    OMTMediaFrame frame = {};
    std::string text;          // metadata frame XML
    std::string frameMetadata; // per-frame metadata
    Napi::Reference<Napi::Value> dataRef;

    void Parse(Napi::Object obj, bool metadataOnly) {
        Napi::Env env = obj.Env();
        std::memset(&frame, 0, sizeof(frame));

        frame.Type = static_cast<OMTFrameType>(OptInt(obj, "type", OMTFrameType_None));
        if (metadataOnly && frame.Type != OMTFrameType_Metadata)
            ThrowRange(env, "Only metadata frames can be sent from a receiver");

        Napi::Value ts = obj.Get("timestamp");
        if (!Present(ts)) {
            frame.Timestamp = -1;
        } else if (ts.IsBigInt()) {
            bool lossless;
            frame.Timestamp = ts.As<Napi::BigInt>().Int64Value(&lossless);
        } else if (ts.IsNumber()) {
            frame.Timestamp = ts.As<Napi::Number>().Int64Value();
        } else {
            ThrowType(env, "frame.timestamp must be a bigint or a number");
        }

        switch (frame.Type) {
            case OMTFrameType_Metadata: ParseMetadata(obj); break;
            case OMTFrameType_Video:    ParseVideo(obj);    break;
            case OMTFrameType_Audio:    ParseAudio(obj);    break;
            default: ThrowRange(env, "frame.type must be FrameType.Video, FrameType.Audio or FrameType.Metadata");
        }

        Napi::Value fm = obj.Get("frameMetadata");
        if (frame.Type != OMTFrameType_Metadata && Present(fm)) {
            if (!fm.IsString()) ThrowType(env, "frame.frameMetadata must be a string");
            frameMetadata = fm.As<Napi::String>().Utf8Value();
            frame.FrameMetadata = frameMetadata.data();
            frame.FrameMetadataLength = static_cast<int>(frameMetadata.size()) + 1;
        }
    }

private:
    void UseBytes(Napi::Value v, const char* what) {
        uint8_t* data = nullptr;
        size_t length = 0;
        if (!BytesOf(v, data, length))
            ThrowType(v.Env(), std::string(what) + " must be a Buffer, TypedArray, DataView or ArrayBuffer");
        if (length > INT32_MAX) ThrowRange(v.Env(), std::string(what) + " is too large");
        dataRef = Napi::Persistent(v);
        frame.Data = data;
        frame.DataLength = static_cast<int>(length);
    }

    void ParseMetadata(Napi::Object obj) {
        Napi::Env env = obj.Env();
        // libomt carries metadata frames as a null-terminated string in Data.
        // Older versions of this package put it in frameMetadata: accept both.
        Napi::Value v = obj.Get("data");
        if (!Present(v)) v = obj.Get("frameMetadata");
        if (v.IsString()) {
            text = v.As<Napi::String>().Utf8Value();
        } else {
            uint8_t* data = nullptr;
            size_t length = 0;
            if (!BytesOf(v, data, length))
                ThrowType(env, "A metadata frame needs data: an XML string");
            text.assign(reinterpret_cast<char*>(data), strnlen(reinterpret_cast<char*>(data), length));
        }
        frame.Data = text.data();
        frame.DataLength = static_cast<int>(text.size()) + 1;
    }

    void ParseVideo(Napi::Object obj) {
        Napi::Env env = obj.Env();
        frame.Codec       = static_cast<OMTCodec>(OptInt(obj, "codec", 0));
        frame.Width       = OptInt(obj, "width", 0);
        frame.Height      = OptInt(obj, "height", 0);
        frame.Stride      = OptInt(obj, "stride", 0);
        frame.Flags       = static_cast<OMTVideoFlags>(OptInt(obj, "flags", OMTVideoFlags_None));
        frame.FrameRateN  = OptInt(obj, "frameRateN", 30);
        frame.FrameRateD  = OptInt(obj, "frameRateD", 1);
        frame.ColorSpace  = static_cast<OMTColorSpace>(OptInt(obj, "colorSpace", OMTColorSpace_Undefined));

        Napi::Value ar = obj.Get("aspectRatio");
        if (Present(ar)) {
            if (!ar.IsNumber()) ThrowType(env, "frame.aspectRatio must be a number");
            frame.AspectRatio = ar.As<Napi::Number>().FloatValue();
        } else if (frame.Height > 0) {
            frame.AspectRatio = static_cast<float>(frame.Width) / static_cast<float>(frame.Height);
        }

        if (frame.Codec == 0) ThrowRange(env, "frame.codec is required for video frames");
        if (frame.Width <= 0 || frame.Height <= 0)
            ThrowRange(env, "frame.width and frame.height must be positive");
        if (frame.Stride <= 0) ThrowRange(env, "frame.stride must be positive");
        // libomt paces sends to the frame rate: a zero rate blocks forever.
        if (frame.FrameRateN <= 0 || frame.FrameRateD <= 0)
            ThrowRange(env, "frame.frameRateN and frame.frameRateD must be positive");

        UseBytes(obj.Get("data"), "frame.data");
        if (frame.Codec != OMTCodec_VMX1 &&
            static_cast<int64_t>(frame.DataLength) < static_cast<int64_t>(frame.Stride) * frame.Height)
            ThrowRange(env, "frame.data is smaller than stride * height");
    }

    void ParseAudio(Napi::Object obj) {
        Napi::Env env = obj.Env();
        frame.Codec             = static_cast<OMTCodec>(OptInt(obj, "codec", OMTCodec_FPA1));
        frame.SampleRate        = OptInt(obj, "sampleRate", 0);
        frame.Channels          = OptInt(obj, "channels", 0);
        frame.SamplesPerChannel = OptInt(obj, "samplesPerChannel", 0);
        if (frame.SampleRate <= 0 || frame.Channels <= 0 || frame.SamplesPerChannel <= 0)
            ThrowRange(env, "frame.sampleRate, frame.channels and frame.samplesPerChannel must be positive");

        UseBytes(obj.Get("data"), "frame.data");
        int64_t needed = static_cast<int64_t>(frame.Channels) * frame.SamplesPerChannel * 4;
        if (frame.DataLength < needed)
            ThrowRange(env, "frame.data is smaller than channels * samplesPerChannel * 4");
    }
};

// ============================================================
// Incoming frames
// ============================================================

Napi::Value Bytes(Napi::Env env, std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return env.Null();
    // Hand the vector's memory to JS without another copy where the runtime
    // allows external buffers (Electron does not: NewOrCopy copies there).
    auto* owned = new std::vector<uint8_t>(std::move(bytes));
    return Napi::Buffer<uint8_t>::NewOrCopy(env, owned->data(), owned->size(),
        [](Napi::Env, uint8_t*, std::vector<uint8_t>* v) { delete v; }, owned);
}

// A deep copy of a frame libomt returned: its memory is only valid until the
// next call on the same instance.
struct ReceivedFrame {
    bool present = false;
    OMTMediaFrame frame = {};
    std::vector<uint8_t> data;
    std::vector<uint8_t> compressedData;
    std::string frameMetadata;

    void CopyFrom(const OMTMediaFrame* f) {
        if (!f) return;
        present = true;
        frame = *f;
        if (f->Data && f->DataLength > 0) {
            auto* p = static_cast<const uint8_t*>(f->Data);
            data.assign(p, p + f->DataLength);
        }
        if (f->CompressedData && f->CompressedLength > 0) {
            auto* p = static_cast<const uint8_t*>(f->CompressedData);
            compressedData.assign(p, p + f->CompressedLength);
        }
        frameMetadata = NullTerminatedString(f->FrameMetadata, f->FrameMetadataLength);
    }

    Napi::Value ToJS(Napi::Env env) {
        if (!present) return env.Null();
        auto obj = Napi::Object::New(env);
        obj.Set("type",              Napi::Number::New(env, frame.Type));
        obj.Set("timestamp",         Napi::BigInt::New(env, static_cast<int64_t>(frame.Timestamp)));
        obj.Set("codec",             Napi::Number::New(env, frame.Codec));
        obj.Set("width",             Napi::Number::New(env, frame.Width));
        obj.Set("height",            Napi::Number::New(env, frame.Height));
        obj.Set("stride",            Napi::Number::New(env, frame.Stride));
        obj.Set("flags",             Napi::Number::New(env, frame.Flags));
        obj.Set("frameRateN",        Napi::Number::New(env, frame.FrameRateN));
        obj.Set("frameRateD",        Napi::Number::New(env, frame.FrameRateD));
        obj.Set("aspectRatio",       Napi::Number::New(env, frame.AspectRatio));
        obj.Set("colorSpace",        Napi::Number::New(env, frame.ColorSpace));
        obj.Set("sampleRate",        Napi::Number::New(env, frame.SampleRate));
        obj.Set("channels",          Napi::Number::New(env, frame.Channels));
        obj.Set("samplesPerChannel", Napi::Number::New(env, frame.SamplesPerChannel));
        if (frame.Type == OMTFrameType_Metadata) {
            std::string xml = NullTerminatedString(data.data(), static_cast<int>(data.size()));
            obj.Set("metadata", Napi::String::New(env, xml));
        }
        obj.Set("data",           Bytes(env, data));
        obj.Set("compressedData", Bytes(env, compressedData));
        obj.Set("frameMetadata",  frameMetadata.empty()
            ? env.Null() : Napi::String::New(env, frameMetadata).As<Napi::Value>());
        return obj;
    }
};

Napi::Object TallyResultToJS(Napi::Env env, int changed, const OMTTally& tally) {
    auto t = Napi::Object::New(env);
    t.Set("preview", Napi::Number::New(env, tally.preview));
    t.Set("program", Napi::Number::New(env, tally.program));
    auto res = Napi::Object::New(env);
    res.Set("changed", Napi::Number::New(env, changed));
    res.Set("tally", t);
    return res;
}

Napi::Object StatisticsToJS(Napi::Env env, const OMTStatistics& s) {
    auto obj = Napi::Object::New(env);
    obj.Set("bytesSent",              Napi::BigInt::New(env, s.BytesSent));
    obj.Set("bytesReceived",          Napi::BigInt::New(env, s.BytesReceived));
    obj.Set("bytesSentSinceLast",     Napi::BigInt::New(env, s.BytesSentSinceLast));
    obj.Set("bytesReceivedSinceLast", Napi::BigInt::New(env, s.BytesReceivedSinceLast));
    obj.Set("frames",                 Napi::BigInt::New(env, s.Frames));
    obj.Set("framesSinceLast",        Napi::BigInt::New(env, s.FramesSinceLast));
    obj.Set("framesDropped",          Napi::BigInt::New(env, s.FramesDropped));
    obj.Set("codecTime",              Napi::BigInt::New(env, s.CodecTime));
    obj.Set("codecTimeSinceLast",     Napi::BigInt::New(env, s.CodecTimeSinceLast));
    return obj;
}

// ============================================================
// Send queue
//
// libomt's omt_send() blocks: it encodes the frame and, with generated
// timestamps, waits for the frame's slot at the stream's rate. Each sender
// runs its sends on its own threads, one per frame type, started on first
// use: frames of one type stay in order, a video frame waiting for its slot
// does not hold up audio, and waiting sends never occupy the libuv thread
// pool that receive() and the rest of the application share.
// ============================================================

struct SendJob {
    std::shared_ptr<SendHandle> owner;
    OutgoingFrame frame;
    Napi::Promise::Deferred deferred;
    int result = 0;

    explicit SendJob(Napi::Env env) : deferred(Napi::Promise::Deferred::New(env)) {}
};

void CompleteSend(Napi::Env env, Napi::Function, std::nullptr_t*, SendJob* job);
using SendDone = Napi::TypedThreadSafeFunction<std::nullptr_t, SendJob, CompleteSend>;

struct SendHandle {
    SendHandle(Napi::Env env, omt_send_t* p) : ptr(p) {
        // When the environment shuts down, Node may finalize the thread-safe
        // function before this handle: it must not be released after that.
        done = SendDone::New(env, "omt:send", 0, 1, nullptr,
            [](Napi::Env, std::shared_ptr<bool>* closed, std::nullptr_t*) {
                **closed = true;
                delete closed;
            },
            new std::shared_ptr<bool>(doneClosed));
        done.Unref(env);  // an idle sender must not keep the process alive
    }

    // Runs on the JS thread, once no send is queued or running.
    ~SendHandle() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        wake.notify_all();
        for (auto& stream : streams)
            if (stream.thread.joinable()) stream.thread.join();
        omt_send_destroy(ptr);
        if (!*doneClosed) done.Release();
    }

    SendHandle(const SendHandle&) = delete;
    SendHandle& operator=(const SendHandle&) = delete;

    // JS thread.
    void Enqueue(Napi::Env env, SendJob* job) {
        if (pending++ == 0) done.Ref(env);
        Stream& stream = streams[StreamIndex(job->frame.frame.Type)];
        {
            std::lock_guard<std::mutex> lock(mutex);
            stream.jobs.push_back(job);
            if (!stream.thread.joinable())
                stream.thread = std::thread([this, &stream] { Run(stream); });
        }
        wake.notify_all();
    }

    // JS thread.
    void Finished(Napi::Env env) {
        if (--pending == 0) done.Unref(env);
    }

    omt_send_t* ptr;

private:
    struct Stream {
        std::deque<SendJob*> jobs;
        std::thread thread;
    };

    static int StreamIndex(OMTFrameType type) {
        return type == OMTFrameType_Video ? 0 : type == OMTFrameType_Audio ? 1 : 2;
    }

    void Run(Stream& stream) {
        for (;;) {
            SendJob* job;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [&] { return stopping || !stream.jobs.empty(); });
                if (stream.jobs.empty()) return;
                job = stream.jobs.front();
                stream.jobs.pop_front();
            }
            job->result = omt_send(ptr, &job->frame.frame);
            // On failure the environment is shutting down: leave the job (and
            // with it this handle) alone rather than free it on this thread.
            done.NonBlockingCall(job);
        }
    }

    std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false;
    Stream streams[3];  // video, audio, metadata
    SendDone done;
    std::shared_ptr<bool> doneClosed = std::make_shared<bool>(false);  // JS thread only
    size_t pending = 0;  // JS thread only
};

void CompleteSend(Napi::Env env, Napi::Function, std::nullptr_t*, SendJob* job) {
    std::unique_ptr<SendJob> owned(job);
    if (env == nullptr) return;
    job->deferred.Resolve(Napi::Number::New(env, job->result));
    job->owner->Finished(env);
}

// ============================================================
// Async workers
// ============================================================

class PromiseWorker : public Napi::AsyncWorker {
public:
    explicit PromiseWorker(Napi::Env env, const char* name)
        : Napi::AsyncWorker(env, name), deferred_(Napi::Promise::Deferred::New(env)) {}

    Napi::Promise Promise() { return deferred_.Promise(); }

protected:
    void OnError(const Napi::Error& e) override { deferred_.Reject(e.Value()); }
    Napi::Promise::Deferred deferred_;
};

class ReceiveWorker : public PromiseWorker {
public:
    ReceiveWorker(Napi::Env env, std::shared_ptr<ReceiveHandle> handle, OMTFrameType types, int timeout)
        : PromiseWorker(env, "omt:receive"), handle_(std::move(handle)), types_(types), timeout_(timeout) {}

    void Execute() override { frame_.CopyFrom(omt_receive(handle_->ptr, types_, timeout_)); }
    void OnOK() override { deferred_.Resolve(frame_.ToJS(Env())); }

private:
    std::shared_ptr<ReceiveHandle> handle_;
    OMTFrameType types_;
    int timeout_;
    ReceivedFrame frame_;
};

class SendReceiveWorker : public PromiseWorker {
public:
    SendReceiveWorker(Napi::Env env, std::shared_ptr<SendHandle> handle, int timeout)
        : PromiseWorker(env, "omt:sendReceive"), handle_(std::move(handle)), timeout_(timeout) {}

    void Execute() override { frame_.CopyFrom(omt_send_receive(handle_->ptr, timeout_)); }
    void OnOK() override { deferred_.Resolve(frame_.ToJS(Env())); }

private:
    std::shared_ptr<SendHandle> handle_;
    int timeout_;
    ReceivedFrame frame_;
};

template <typename H, int (*GetTally)(decltype(H::ptr), int, OMTTally*)>
class TallyWorker : public PromiseWorker {
public:
    TallyWorker(Napi::Env env, std::shared_ptr<H> handle, int timeout)
        : PromiseWorker(env, "omt:tally"), handle_(std::move(handle)), timeout_(timeout) {}

    void Execute() override { changed_ = GetTally(handle_->ptr, timeout_, &tally_); }
    void OnOK() override { deferred_.Resolve(TallyResultToJS(Env(), changed_, tally_)); }

private:
    std::shared_ptr<H> handle_;
    int timeout_;
    int changed_ = 0;
    OMTTally tally_ = {};
};

template <typename Worker, typename... Args>
Napi::Value Start(Napi::Env env, Args&&... args) {
    auto* worker = new Worker(env, std::forward<Args>(args)...);
    Napi::Promise promise = worker->Promise();
    worker->Queue();
    return promise;
}

int TimeoutArg(const Napi::CallbackInfo& info, size_t index) {
    int timeout = IntArg(info, index, "timeout");
    if (timeout < 0) ThrowRange(info.Env(), "timeout must not be negative");
    return timeout;
}

// ============================================================
// Discovery
//
// On Linux libomt discovers sources through the Avahi daemon. When the Avahi
// library is installed but the daemon is not running, libomt passes a failed
// client on to Avahi, which aborts the whole process. Before libomt's
// discovery starts (with the first sender, receiver or getAddresses call),
// check that a client can connect, and throw a JS error if not. Setting a
// DiscoveryServer does not help: libomt starts Avahi discovery regardless.
// ============================================================

#ifdef __linux__
std::string AvahiProblem() {
    void* common = dlopen("libavahi-common.so.3", RTLD_NOW | RTLD_GLOBAL);
    void* client = dlopen("libavahi-client.so.3", RTLD_NOW | RTLD_GLOBAL);
    if (!common || !client)
        return "OMT discovery needs the Avahi client library (libavahi-client3 on Debian and Ubuntu, avahi-libs on Fedora)";

    using PollNew = void* (*)();
    using PollGet = const void* (*)(void*);
    using PollFree = void (*)(void*);
    using ClientNew = void* (*)(const void*, int, void*, void*, int*);
    using ClientFree = void (*)(void*);
    using StrError = const char* (*)(int);
    auto pollNew = reinterpret_cast<PollNew>(dlsym(common, "avahi_simple_poll_new"));
    auto pollGet = reinterpret_cast<PollGet>(dlsym(common, "avahi_simple_poll_get"));
    auto pollFree = reinterpret_cast<PollFree>(dlsym(common, "avahi_simple_poll_free"));
    auto clientNew = reinterpret_cast<ClientNew>(dlsym(client, "avahi_client_new"));
    auto clientFree = reinterpret_cast<ClientFree>(dlsym(client, "avahi_client_free"));
    auto strError = reinterpret_cast<StrError>(dlsym(common, "avahi_strerror"));
    if (!pollNew || !pollGet || !pollFree || !clientNew || !clientFree || !strError)
        return {};  // an unexpected Avahi: let libomt deal with it

    void* poll = pollNew();
    if (!poll) return "Could not start Avahi";
    int error = 0;
    void* c = clientNew(pollGet(poll), 0, nullptr, nullptr, &error);
    std::string problem;
    if (c) {
        clientFree(c);
    } else {
        problem = std::string("OMT discovery needs the Avahi daemon (avahi-daemon) to be running: ") +
                  strError(error);
    }
    pollFree(poll);
    return problem;
}

void EnsureDiscoveryCanStart(Napi::Env env) {
    static bool ready = false;  // JS thread only
    if (ready) return;
    std::string problem = AvahiProblem();
    if (!problem.empty()) {
        Napi::Error err = Napi::Error::New(env, problem);
        err.Set("code", Napi::String::New(env, "ERR_OMT_NO_AVAHI"));
        throw err;
    }
    ready = true;  // libomt's discovery is a singleton: once started, it stays
}
#else
void EnsureDiscoveryCanStart(Napi::Env) {}
#endif

Napi::Value DiscoveryGetAddresses(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    EnsureDiscoveryCanStart(env);
    int count = 0;
    char** addrs = omt_discovery_getaddresses(&count);
    auto result = Napi::Array::New(env);
    for (int i = 0; addrs && i < count; i++)
        if (addrs[i]) result.Set(result.Length(), Napi::String::New(env, addrs[i]));
    return result;
}

// ============================================================
// Receive
// ============================================================

Napi::Value ReceiveCreate(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::string address = StringArg(info, 0, "address");
    auto types  = static_cast<OMTFrameType>(IntArg(info, 1, "frameTypes"));
    auto format = static_cast<OMTPreferredVideoFormat>(IntArg(info, 2, "format"));
    auto flags  = static_cast<OMTReceiveFlags>(IntArg(info, 3, "flags"));
    EnsureDiscoveryCanStart(env);
    omt_receive_t* inst = omt_receive_create(address.c_str(), types, format, flags);
    if (!inst) return env.Null();
    return Wrap(env, std::make_shared<ReceiveHandle>(inst));
}

Napi::Value ReceiveDestroy(const Napi::CallbackInfo& info) {
    HolderArg<ReceiveHandle>(info)->handle.reset();
    return info.Env().Undefined();
}

Napi::Value Receive(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<ReceiveHandle>(info, "Receiver");
    auto types = static_cast<OMTFrameType>(IntArg(info, 1, "frameTypes"));
    return Start<ReceiveWorker>(info.Env(), std::move(handle), types, TimeoutArg(info, 2));
}

Napi::Value ReceiveSend(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<ReceiveHandle>(info, "Receiver");
    OutgoingFrame frame;
    frame.Parse(ObjectArg(info, 1, "frame"), true);
    return Napi::Number::New(info.Env(), omt_receive_send(handle->ptr, &frame.frame));
}

Napi::Value ReceiveSetTally(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<ReceiveHandle>(info, "Receiver");
    auto obj = ObjectArg(info, 1, "tally");
    OMTTally tally = {};
    tally.preview = obj.Get("preview").ToBoolean() ? 1 : 0;
    tally.program = obj.Get("program").ToBoolean() ? 1 : 0;
    omt_receive_settally(handle->ptr, &tally);
    return info.Env().Undefined();
}

Napi::Value ReceiveGetTally(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<ReceiveHandle>(info, "Receiver");
    return Start<TallyWorker<ReceiveHandle, omt_receive_gettally>>(
        info.Env(), std::move(handle), TimeoutArg(info, 1));
}

Napi::Value ReceiveSetFlags(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<ReceiveHandle>(info, "Receiver");
    omt_receive_setflags(handle->ptr, static_cast<OMTReceiveFlags>(IntArg(info, 1, "flags")));
    return info.Env().Undefined();
}

Napi::Value ReceiveSetSuggestedQuality(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<ReceiveHandle>(info, "Receiver");
    omt_receive_setsuggestedquality(handle->ptr, static_cast<OMTQuality>(IntArg(info, 1, "quality")));
    return info.Env().Undefined();
}

Napi::Value ReceiveGetSenderInformation(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto handle = HandleArg<ReceiveHandle>(info, "Receiver");
    OMTSenderInfo si = {};
    omt_receive_getsenderinformation(handle->ptr, &si);
    auto obj = Napi::Object::New(env);
    obj.Set("productName",  Napi::String::New(env, NullTerminatedString(si.ProductName,  OMT_MAX_STRING_LENGTH)));
    obj.Set("manufacturer", Napi::String::New(env, NullTerminatedString(si.Manufacturer, OMT_MAX_STRING_LENGTH)));
    obj.Set("version",      Napi::String::New(env, NullTerminatedString(si.Version,      OMT_MAX_STRING_LENGTH)));
    return obj;
}

Napi::Value ReceiveGetVideoStatistics(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<ReceiveHandle>(info, "Receiver");
    OMTStatistics stats = {};
    omt_receive_getvideostatistics(handle->ptr, &stats);
    return StatisticsToJS(info.Env(), stats);
}

Napi::Value ReceiveGetAudioStatistics(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<ReceiveHandle>(info, "Receiver");
    OMTStatistics stats = {};
    omt_receive_getaudiostatistics(handle->ptr, &stats);
    return StatisticsToJS(info.Env(), stats);
}

// ============================================================
// Send
// ============================================================

Napi::Value SendCreate(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    std::string name = StringArg(info, 0, "name");
    auto quality = static_cast<OMTQuality>(IntArg(info, 1, "quality"));
    EnsureDiscoveryCanStart(env);
    omt_send_t* inst = omt_send_create(name.c_str(), quality);
    if (!inst) return env.Null();
    return Wrap(env, std::make_shared<SendHandle>(env, inst));
}

Napi::Value SendDestroy(const Napi::CallbackInfo& info) {
    HolderArg<SendHandle>(info)->handle.reset();
    return info.Env().Undefined();
}

Napi::Value SendSetSenderInformation(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    auto obj = ObjectArg(info, 1, "info");
    OMTSenderInfo si = {};
    auto copy = [&](const char* key, char* dst) {
        Napi::Value v = obj.Get(key);
        if (!Present(v)) return;
        if (!v.IsString()) ThrowType(info.Env(), std::string("info.") + key + " must be a string");
        std::string s = v.As<Napi::String>().Utf8Value();
        std::snprintf(dst, OMT_MAX_STRING_LENGTH, "%s", s.c_str());
    };
    copy("productName", si.ProductName);
    copy("manufacturer", si.Manufacturer);
    copy("version", si.Version);
    omt_send_setsenderinformation(handle->ptr, &si);
    return info.Env().Undefined();
}

Napi::Value SendAddConnectionMetadata(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    std::string meta = StringArg(info, 1, "metadata");
    omt_send_addconnectionmetadata(handle->ptr, meta.c_str());
    return info.Env().Undefined();
}

Napi::Value SendClearConnectionMetadata(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    omt_send_clearconnectionmetadata(handle->ptr);
    return info.Env().Undefined();
}

Napi::Value SendSetRedirect(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    if (info.Length() < 2 || !Present(info[1])) {
        omt_send_setredirect(handle->ptr, nullptr);
    } else {
        std::string addr = StringArg(info, 1, "address");
        omt_send_setredirect(handle->ptr, addr.c_str());
    }
    return info.Env().Undefined();
}

Napi::Value SendGetAddress(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    char buf[OMT_MAX_STRING_LENGTH] = {};
    omt_send_getaddress(handle->ptr, buf, OMT_MAX_STRING_LENGTH);
    return Napi::String::New(info.Env(), NullTerminatedString(buf, OMT_MAX_STRING_LENGTH));
}

Napi::Value Send(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto handle = HandleArg<SendHandle>(info, "Sender");
    auto job = std::make_unique<SendJob>(env);
    job->frame.Parse(ObjectArg(info, 1, "frame"), false);
    job->owner = handle;
    Napi::Promise promise = job->deferred.Promise();
    handle->Enqueue(env, job.release());
    return promise;
}

Napi::Value SendConnections(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    return Napi::Number::New(info.Env(), omt_send_connections(handle->ptr));
}

Napi::Value SendReceive(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    return Start<SendReceiveWorker>(info.Env(), std::move(handle), TimeoutArg(info, 1));
}

Napi::Value SendGetTally(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    return Start<TallyWorker<SendHandle, omt_send_gettally>>(
        info.Env(), std::move(handle), TimeoutArg(info, 1));
}

Napi::Value SendGetVideoStatistics(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    OMTStatistics stats = {};
    omt_send_getvideostatistics(handle->ptr, &stats);
    return StatisticsToJS(info.Env(), stats);
}

Napi::Value SendGetAudioStatistics(const Napi::CallbackInfo& info) {
    auto handle = HandleArg<SendHandle>(info, "Sender");
    OMTStatistics stats = {};
    omt_send_getaudiostatistics(handle->ptr, &stats);
    return StatisticsToJS(info.Env(), stats);
}

// ============================================================
// Logging and settings
// ============================================================

Napi::Value SetLoggingFilename(const Napi::CallbackInfo& info) {
    if (info.Length() < 1 || !Present(info[0])) {
        omt_setloggingfilename(nullptr);
    } else {
        std::string filename = StringArg(info, 0, "filename");
        omt_setloggingfilename(filename.c_str());
    }
    return info.Env().Undefined();
}

Napi::Value SettingsGetString(const Napi::CallbackInfo& info) {
    std::string name = StringArg(info, 0, "name");
    char value[OMT_MAX_STRING_LENGTH] = {};
    omt_settings_get_string(name.c_str(), value, OMT_MAX_STRING_LENGTH);
    return Napi::String::New(info.Env(), NullTerminatedString(value, OMT_MAX_STRING_LENGTH));
}

Napi::Value SettingsSetString(const Napi::CallbackInfo& info) {
    std::string name = StringArg(info, 0, "name");
    std::string value = StringArg(info, 1, "value");
    omt_settings_set_string(name.c_str(), value.c_str());
    return info.Env().Undefined();
}

Napi::Value SettingsGetInteger(const Napi::CallbackInfo& info) {
    std::string name = StringArg(info, 0, "name");
    return Napi::Number::New(info.Env(), omt_settings_get_integer(name.c_str()));
}

Napi::Value SettingsSetInteger(const Napi::CallbackInfo& info) {
    std::string name = StringArg(info, 0, "name");
    omt_settings_set_integer(name.c_str(), IntArg(info, 1, "value"));
    return info.Env().Undefined();
}

// ============================================================
// Codec library
// ============================================================

#ifdef _WIN32
// libomt loads libvmx.dll by name when it first encodes or decodes, and
// Windows looks for it next to the executable, not next to this addon. Load
// it from here first: LoadLibrary returns an already loaded module of the
// same name, so libomt then finds it wherever the application lives.
void PreloadCodec() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&PreloadCodec), &self))
        return;
    std::wstring path(MAX_PATH, L'\0');
    DWORD len;
    while ((len = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()))) == path.size())
        path.resize(path.size() * 2);
    if (len == 0) return;
    path.resize(len);
    auto slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    path.resize(slash + 1);
    path += L"libvmx.dll";
    LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}
#else
void PreloadCodec() {}
#endif

Napi::Object Init(Napi::Env env, Napi::Object exports) {
    PreloadCodec();

    auto fn = [&](const char* name, Napi::Function::Callback cb) {
        exports.Set(name, Napi::Function::New(env, cb, name));
    };

    fn("discoveryGetAddresses",       DiscoveryGetAddresses);

    fn("receiveCreate",               ReceiveCreate);
    fn("receiveDestroy",              ReceiveDestroy);
    fn("receive",                     Receive);
    fn("receiveSend",                 ReceiveSend);
    fn("receiveSetTally",             ReceiveSetTally);
    fn("receiveGetTally",             ReceiveGetTally);
    fn("receiveSetFlags",             ReceiveSetFlags);
    fn("receiveSetSuggestedQuality",  ReceiveSetSuggestedQuality);
    fn("receiveGetSenderInformation", ReceiveGetSenderInformation);
    fn("receiveGetVideoStatistics",   ReceiveGetVideoStatistics);
    fn("receiveGetAudioStatistics",   ReceiveGetAudioStatistics);

    fn("sendCreate",                  SendCreate);
    fn("sendDestroy",                 SendDestroy);
    fn("sendSetSenderInformation",    SendSetSenderInformation);
    fn("sendAddConnectionMetadata",   SendAddConnectionMetadata);
    fn("sendClearConnectionMetadata", SendClearConnectionMetadata);
    fn("sendSetRedirect",             SendSetRedirect);
    fn("sendGetAddress",              SendGetAddress);
    fn("send",                        Send);
    fn("sendConnections",             SendConnections);
    fn("sendReceive",                 SendReceive);
    fn("sendGetTally",                SendGetTally);
    fn("sendGetVideoStatistics",      SendGetVideoStatistics);
    fn("sendGetAudioStatistics",      SendGetAudioStatistics);

    fn("setLoggingFilename",          SetLoggingFilename);
    fn("settingsGetString",           SettingsGetString);
    fn("settingsSetString",           SettingsSetString);
    fn("settingsGetInteger",          SettingsGetInteger);
    fn("settingsSetInteger",          SettingsSetInteger);

    // Enum values straight from libomt.h, so index.js can check its copy.
    auto constants = Napi::Object::New(env);
    auto set = [&](const char* name, int value) { constants.Set(name, Napi::Number::New(env, value)); };
    set("FrameType.Metadata", OMTFrameType_Metadata);
    set("FrameType.Video", OMTFrameType_Video);
    set("FrameType.Audio", OMTFrameType_Audio);
    set("Codec.VMX1", OMTCodec_VMX1);
    set("Codec.FPA1", OMTCodec_FPA1);
    set("Codec.UYVY", OMTCodec_UYVY);
    set("Codec.YUY2", OMTCodec_YUY2);
    set("Codec.BGRA", OMTCodec_BGRA);
    set("Codec.NV12", OMTCodec_NV12);
    set("Codec.YV12", OMTCodec_YV12);
    set("Codec.UYVA", OMTCodec_UYVA);
    set("Codec.P216", OMTCodec_P216);
    set("Codec.PA16", OMTCodec_PA16);
    set("Quality.Default", OMTQuality_Default);
    set("Quality.Low", OMTQuality_Low);
    set("Quality.Medium", OMTQuality_Medium);
    set("Quality.High", OMTQuality_High);
    set("ColorSpace.Undefined", OMTColorSpace_Undefined);
    set("ColorSpace.BT601", OMTColorSpace_BT601);
    set("ColorSpace.BT709", OMTColorSpace_BT709);
    set("VideoFlags.Interlaced", OMTVideoFlags_Interlaced);
    set("VideoFlags.Alpha", OMTVideoFlags_Alpha);
    set("VideoFlags.PreMultiplied", OMTVideoFlags_PreMultiplied);
    set("VideoFlags.Preview", OMTVideoFlags_Preview);
    set("VideoFlags.HighBitDepth", OMTVideoFlags_HighBitDepth);
    set("PreferredVideoFormat.UYVY", OMTPreferredVideoFormat_UYVY);
    set("PreferredVideoFormat.UYVYorBGRA", OMTPreferredVideoFormat_UYVYorBGRA);
    set("PreferredVideoFormat.BGRA", OMTPreferredVideoFormat_BGRA);
    set("PreferredVideoFormat.UYVYorUYVA", OMTPreferredVideoFormat_UYVYorUYVA);
    set("PreferredVideoFormat.UYVYorUYVAorP216orPA16", OMTPreferredVideoFormat_UYVYorUYVAorP216orPA16);
    set("PreferredVideoFormat.P216", OMTPreferredVideoFormat_P216);
    set("ReceiveFlags.Preview", OMTReceiveFlags_Preview);
    set("ReceiveFlags.IncludeCompressed", OMTReceiveFlags_IncludeCompressed);
    set("ReceiveFlags.CompressedOnly", OMTReceiveFlags_CompressedOnly);
    exports.Set("constants", constants);

    return exports;
}

}  // namespace

NODE_API_MODULE(omt, Init)
