#include "workspace/datafile/audio_inspect_driver.hpp"

#include "format/value_format.hpp"
#include "workspace/var_service.hpp"

#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <numkit/value/struct_ops.hpp>

namespace numkit::ide {

namespace {

inline constexpr keel::usize kMaxCachedAudioFiles = 4u;
inline constexpr keel::u64 kMaxCachedPlanarSamples = 4u * 1024u * 1024u; // 16 MiB f32
inline constexpr keel::u64 kMaxSignalWindowFrames = 4u * 1024u * 1024u;
inline constexpr keel::u32 kMaxOverviewBucketsPerChannel = 1024u;
inline constexpr keel::u64 kSeekOverviewProbeFrames = 256u;
inline constexpr keel::u64 kMaxStatsAudioFrames = 2u * 1024u * 1024u;
inline constexpr keel::u64 kSlidingTileChunkFrames = 65536u;

[[nodiscard]] keel::String uppercaseAudioFormatLabel(keel::audiofile::AudioFormat fmt) {
    using keel::audiofile::AudioFormat;
    switch (fmt) {
    case AudioFormat::Wav:    return keel::String::from("WAV");
    case AudioFormat::Flac:   return keel::String::from("FLAC");
    case AudioFormat::Mp3:    return keel::String::from("MP3");
    case AudioFormat::Aiff:   return keel::String::from("AIFF");
    case AudioFormat::Au:     return keel::String::from("AU");
    case AudioFormat::W64:    return keel::String::from("W64");
    case AudioFormat::Rf64:   return keel::String::from("RF64");
    case AudioFormat::Bw64:   return keel::String::from("BW64");
    case AudioFormat::Caf:    return keel::String::from("CAF");
    default:                  return keel::String::from("AUDIO");
    }
}

[[nodiscard]] keel::String formatAudioEncodingLabel(const keel::audiofile::AudioHeader& hdr) {
    if (!hdr.info.compression_method.empty()) {
        if (hdr.info.bits_per_sample > 0u) {
            return keel::format("{}-bit {}", hdr.info.bits_per_sample, hdr.info.compression_method);
        }
        return hdr.info.compression_method.clone();
    }
    if (hdr.native_sample_type == keel::audiofile::SampleFormat::F32 ||
        hdr.native_sample_type == keel::audiofile::SampleFormat::F64) {
        return keel::format("{}-bit IEEE Float", hdr.info.bits_per_sample > 0u ? hdr.info.bits_per_sample : 32u);
    }
    if (hdr.info.bits_per_sample > 0u) {
        return keel::format("{}-bit PCM", hdr.info.bits_per_sample);
    }
    return keel::String::from("PCM");
}

[[nodiscard]] Value buildAudioMetadataStruct(
    keel::StringRef file_path,
    const keel::audiofile::AudioHeader& hdr
) {
    Value st = structs::create();
    structs::setField(st, 0u, "Filename", Value::fromString(file_path));
    structs::setField(st, 0u, "Format", Value::fromString(uppercaseAudioFormatLabel(hdr.info.format).as_ref()));
    structs::setField(
        st, 0u, "CompressionMethod",
        Value::fromString(hdr.info.compression_method.empty() ? keel::StringRef("Uncompressed") : hdr.info.compression_method.as_ref())
    );
    structs::setField(st, 0u, "NumChannels", Value::scalar(keel::as<keel::f64>(hdr.info.channels)));
    structs::setField(st, 0u, "SampleRate", Value::scalar(hdr.info.sample_rate));
    structs::setField(st, 0u, "TotalSamples", Value::scalar(keel::as<keel::f64>(hdr.info.total_frames)));
    structs::setField(st, 0u, "Duration", Value::scalar(hdr.info.duration_sec));
    structs::setField(st, 0u, "BitsPerSample", Value::scalar(keel::as<keel::f64>(hdr.info.bits_per_sample)));
    structs::setField(st, 0u, "Title", Value::fromString(hdr.info.metadata.title.as_ref()));
    structs::setField(st, 0u, "Artist", Value::fromString(hdr.info.metadata.artist.as_ref()));
    structs::setField(st, 0u, "Comment", Value::fromString(hdr.info.metadata.comment.as_ref()));
    return st;
}

void computeOverviewFromPlanarF32(
    keel::ArrayRef<keel::f32> planar,
    keel::u64 total_frames,
    keel::u32 channels,
    WireSignalMeta& meta
) {
    if (total_frames == 0u || channels == 0u || planar.size() < keel::as<keel::usize>(total_frames * channels)) {
        meta.overview_buckets_per_channel = 0u;
        meta.overview_buckets.clear();
        return;
    }
    const keel::u32 nb = keel::as<keel::u32>(
        keel::min<keel::u64>(total_frames, kMaxOverviewBucketsPerChannel)
    );
    meta.overview_buckets_per_channel = nb;
    meta.overview_buckets.resize(keel::as<keel::usize>(channels) * nb);

    const keel::usize tf = keel::as<keel::usize>(total_frames);
    for (keel::u32 ch = 0u; ch < channels; ++ch) {
        const keel::f32* ch_ptr = planar.data() + keel::as<keel::usize>(ch) * tf;
        WireSignalOverviewBucket* dst = meta.overview_buckets.data() + keel::as<keel::usize>(ch) * nb;
        for (keel::u32 b = 0u; b < nb; ++b) {
            const keel::usize f0 = keel::as<keel::usize>((keel::as<keel::u64>(b) * total_frames) / nb);
            keel::usize f1 = keel::as<keel::usize>((keel::as<keel::u64>(b + 1u) * total_frames) / nb);
            if (f1 <= f0) f1 = keel::min(tf, f0 + 1u);
            keel::f32 lo = ch_ptr[f0];
            keel::f32 hi = ch_ptr[f0];
            keel::f64 sum_sq = keel::as<keel::f64>(lo) * keel::as<keel::f64>(lo);
            for (keel::usize f = f0 + 1u; f < f1; ++f) {
                const keel::f32 v = ch_ptr[f];
                if (v < lo) lo = v;
                if (v > hi) hi = v;
                const keel::f64 vd = keel::as<keel::f64>(v);
                sum_sq += vd * vd;
            }
            const keel::f32 rms = keel::as<keel::f32>(
                keel::sqrt(sum_sq / keel::as<keel::f64>(f1 - f0))
            );
            dst[b] = WireSignalOverviewBucket{lo, hi, rms};
        }
    }
}

void computeSeekableOverview(
    const keel::ByteReader& reader,
    const keel::audiofile::AudioHeader& hdr,
    WireSignalMeta& meta
) {
    const keel::u64 total_frames = hdr.info.total_frames;
    const keel::u32 channels = hdr.info.channels;
    if (total_frames == 0u || channels == 0u) {
        return;
    }

    if (!hdr.is_seekable) {
        // Non-seekable compressed stream larger than cache budget: decode bounded prefix for overview.
        keel::audiofile::AudioDecodeOptions dopts;
        dopts.start_frame = 0u;
        dopts.end_frame = keel::min<keel::u64>(total_frames, kMaxCachedPlanarSamples / keel::max<keel::u32>(1u, channels));
        dopts.read_metadata = false;
        dopts.layout = keel::audiofile::ChannelLayout::Planar;
        auto dec = keel::audiofile::decode_audio(reader, dopts);
        if (!dec.is_ok() || dec->frames == 0u) return;
        const auto f64s = dec->samples_f64();
        keel::Array<keel::f32> tmp(f64s.size());
        for (keel::usize i = 0u; i < f64s.size(); ++i) tmp[i] = keel::as<keel::f32>(f64s[i]);
        computeOverviewFromPlanarF32(tmp.as_ref(), dec->frames, channels, meta);
        return;
    }

    const keel::u32 nb = keel::as<keel::u32>(
        keel::min<keel::u64>(total_frames, 256u)
    );
    meta.overview_buckets_per_channel = nb;
    meta.overview_buckets.resize(keel::as<keel::usize>(channels) * nb);

    for (keel::u32 b = 0u; b < nb; ++b) {
        const keel::u64 f0 = (keel::as<keel::u64>(b) * total_frames) / nb;
        const keel::u64 span_end = ((keel::as<keel::u64>(b + 1u) * total_frames) / nb);
        const keel::u64 f1 = keel::min(
            total_frames,
            keel::max(f0 + 1u, keel::min(span_end, f0 + kSeekOverviewProbeFrames))
        );

        keel::audiofile::AudioDecodeOptions dopts;
        dopts.start_frame = f0;
        dopts.end_frame = f1;
        dopts.read_metadata = false;
        dopts.layout = keel::audiofile::ChannelLayout::Planar;
        auto dec = keel::audiofile::decode_audio(reader, dopts);
        if (!dec.is_ok() || dec->frames == 0u) {
            for (keel::u32 ch = 0u; ch < channels; ++ch) {
                meta.overview_buckets[keel::as<keel::usize>(ch) * nb + b] = WireSignalOverviewBucket{0.0f, 0.0f, 0.0f};
            }
            continue;
        }
        const auto f64s = dec->samples_f64();
        const keel::usize nf = keel::as<keel::usize>(dec->frames);
        for (keel::u32 ch = 0u; ch < channels; ++ch) {
            const keel::f64* src = f64s.data() + keel::as<keel::usize>(ch) * nf;
            keel::f32 lo = keel::as<keel::f32>(src[0u]);
            keel::f32 hi = lo;
            keel::f64 sum_sq = src[0u] * src[0u];
            for (keel::usize f = 1u; f < nf; ++f) {
                const keel::f64 vd = src[f];
                const keel::f32 v = keel::as<keel::f32>(vd);
                if (v < lo) lo = v;
                if (v > hi) hi = v;
                sum_sq += vd * vd;
            }
            const keel::f32 rms = keel::as<keel::f32>(
                keel::sqrt(sum_sq / keel::as<keel::f64>(nf))
            );
            meta.overview_buckets[keel::as<keel::usize>(ch) * nb + b] = WireSignalOverviewBucket{lo, hi, rms};
        }
    }
}

[[nodiscard]] keel::StringRef stripStepPrefix(keel::StringRef s) noexcept {
    if (!s.empty() && (s[0u] == '/' || s[0u] == '@' || s[0u] == '$')) {
        return s.substr(1u);
    }
    return s;
}

} // namespace

void AudioInspectDriver::appendSupportedFormats(keel::Array<WireDataFormatInfo>& out) const {
    auto add = [&](keel::StringRef ext, keel::StringRef badge, keel::StringRef label) {
        WireDataFormatInfo f;
        f.extension = keel::String::from(ext);
        f.badge = keel::String::from(badge);
        f.type_label = keel::String::from(label);
        f.category = WireDataFormatCategory::Signal;
        out.push_back(keel::move(f));
    };
    add("wav",  "WAV",  "WAV Audio");
    add("flac", "FLAC", "FLAC Audio");
    add("mp3",  "MP3",  "MP3 Audio");
    add("aiff", "AIFF", "AIFF Audio");
    add("aif",  "AIFF", "AIFF Audio");
    add("au",   "AU",   "AU Audio");
    add("w64",  "W64",  "Wave64 Audio");
    add("rf64", "RF64", "RF64 Audio");
}

bool AudioInspectDriver::matchesFormat(
    keel::StringRef ext_lower,
    keel::ByteRef magic_prefix
) const noexcept {
    if (ext_lower == "wav" || ext_lower == "flac" || ext_lower == "mp3" ||
        ext_lower == "aiff" || ext_lower == "aif" || ext_lower == "au" ||
        ext_lower == "w64" || ext_lower == "rf64") {
        return true;
    }
    const auto sniffed = keel::audiofile::sniff_audio_format(magic_prefix);
    return sniffed == keel::audiofile::AudioFormat::Wav ||
           sniffed == keel::audiofile::AudioFormat::Flac ||
           sniffed == keel::audiofile::AudioFormat::Aiff ||
           sniffed == keel::audiofile::AudioFormat::Au ||
           sniffed == keel::audiofile::AudioFormat::W64 ||
           sniffed == keel::audiofile::AudioFormat::Rf64 ||
           sniffed == keel::audiofile::AudioFormat::Bw64;
}

void AudioInspectDriver::invalidateAll() noexcept {
    keel::LockGuard<keel::Mutex> lk(mutex_);
    files_.clear();
}

bool AudioInspectDriver::ensureAudioCached(
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    CachedAudioEntry& out_copy,
    keel::String& err_out
) {
    {
        keel::LockGuard<keel::Mutex> lk(mutex_);
        for (keel::usize i = 0u; i < files_.size(); ++i) {
            if (files_[i].key.matches(key)) {
                out_copy.key = files_[i].key.clone();
                out_copy.header.info = files_[i].header.info.clone();
                out_copy.header.native_sample_type = files_[i].header.native_sample_type;
                out_copy.header.data_offset = files_[i].header.data_offset;
                out_copy.header.data_size = files_[i].header.data_size;
                out_copy.header.frame_stride = files_[i].header.frame_stride;
                out_copy.header.is_seekable = files_[i].header.is_seekable;
                out_copy.signal_meta = files_[i].signal_meta.clone();
                out_copy.metadata_struct = files_[i].metadata_struct;
                out_copy.has_full_planar = files_[i].has_full_planar;
                out_copy.full_planar_f32 = files_[i].full_planar_f32.clone();
                return true;
            }
        }
    }

    keel::UniquePtr<keel::ByteReader> reader;
    try {
        reader = rp.fs->openRead(rp.path.as_ref());
    } catch (...) {
        err_out = keel::format("Failed to open audio file '{}'", rp.path);
        return false;
    }
    if (!reader || reader->size() < 12u) {
        err_out = keel::String::from("Audio file is empty or truncated");
        return false;
    }

    auto hdr_res = keel::audiofile::read_audio_header(*reader);
    if (!hdr_res.is_ok()) {
        err_out = keel::format("Invalid or unsupported audio file '{}'", keel::path_basename(rp.path.as_ref()));
        return false;
    }

    CachedAudioEntry built;
    built.key = key.clone();
    built.header = keel::move(hdr_res.value());
    built.signal_meta.sample_rate_hz = (built.header.info.sample_rate > 0.0) ? built.header.info.sample_rate : 48000.0;
    built.signal_meta.total_frames = built.header.info.total_frames;
    built.signal_meta.channels = built.header.info.channels;
    built.signal_meta.duration_sec = built.header.info.duration_sec;
    built.signal_meta.bits_per_sample = built.header.info.bits_per_sample;
    built.signal_meta.format_label = uppercaseAudioFormatLabel(built.header.info.format);
    built.signal_meta.encoding_label = formatAudioEncodingLabel(built.header);
    built.metadata_struct = buildAudioMetadataStruct(rp.path.as_ref(), built.header);

    const keel::u64 total_samples = built.signal_meta.total_frames * built.signal_meta.channels;
    if (total_samples > 0u && total_samples <= kMaxCachedPlanarSamples) {
        keel::audiofile::AudioDecodeOptions dopts;
        dopts.read_metadata = false;
        dopts.layout = keel::audiofile::ChannelLayout::Planar;
        auto dec = keel::audiofile::decode_audio(*reader, dopts);
        if (dec.is_ok()) {
            built.signal_meta.total_frames = dec->frames;
            if (built.signal_meta.sample_rate_hz > 0.0) {
                built.signal_meta.duration_sec =
                    keel::as<keel::f64>(dec->frames) / built.signal_meta.sample_rate_hz;
            }
            const auto src = dec->samples_f64();
            built.full_planar_f32.resize(src.size());
            for (keel::usize i = 0u; i < src.size(); ++i) {
                built.full_planar_f32[i] = keel::as<keel::f32>(src[i]);
            }
            built.has_full_planar = true;
            computeOverviewFromPlanarF32(
                built.full_planar_f32.as_ref(),
                built.signal_meta.total_frames,
                built.signal_meta.channels,
                built.signal_meta
            );
        }
    } else if (total_samples > 0u) {
        computeSeekableOverview(*reader, built.header, built.signal_meta);
    }

    {
        keel::LockGuard<keel::Mutex> lk(mutex_);
        for (keel::usize i = 0u; i < files_.size(); ++i) {
            if (files_[i].key.norm_path == key.norm_path) {
                files_.erase(i);
                break;
            }
        }
        if (files_.size() >= kMaxCachedAudioFiles) {
            files_.erase(0u);
        }
        CachedAudioEntry stored;
        stored.key = built.key.clone();
        stored.header.info = built.header.info.clone();
        stored.header.native_sample_type = built.header.native_sample_type;
        stored.header.data_offset = built.header.data_offset;
        stored.header.data_size = built.header.data_size;
        stored.header.frame_stride = built.header.frame_stride;
        stored.header.is_seekable = built.header.is_seekable;
        stored.signal_meta = built.signal_meta.clone();
        stored.metadata_struct = built.metadata_struct;
        stored.has_full_planar = built.has_full_planar;
        stored.full_planar_f32 = built.full_planar_f32.clone();
        files_.push_back(keel::move(stored));
    }

    out_copy = keel::move(built);
    return true;
}

bool AudioInspectDriver::readLargeAudioFramesPlanarF32(
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    keel::u64 total_frames,
    keel::u32 channels,
    keel::u64 frame0,
    keel::u64 frame1,
    keel::Array<keel::f32>& out_planar,
    keel::usize& out_frames,
    keel::String& err_out
) {
    out_frames = 0u;
    out_planar.clear();
    if (frame1 <= frame0 || channels == 0u) {
        return true;
    }
    const keel::u64 req_count = frame1 - frame0;

    // 1. Check sliding chunk cache when request fits within `kSlidingTileChunkFrames`
    if (req_count <= kSlidingTileChunkFrames) {
        keel::LockGuard<keel::Mutex> lk(mutex_);
        for (keel::usize i = 0u; i < files_.size(); ++i) {
            const CachedAudioEntry& ce = files_[i];
            if (!ce.key.matches(key) || ce.chunk_frame_count == 0u) {
                continue;
            }
            if (frame0 >= ce.chunk_start_frame &&
                frame1 <= ce.chunk_start_frame + ce.chunk_frame_count) {
                const keel::usize local0 = keel::as<keel::usize>(frame0 - ce.chunk_start_frame);
                const keel::usize cnt = keel::as<keel::usize>(req_count);
                const keel::usize stride = keel::as<keel::usize>(ce.chunk_frame_count);
                out_planar.resize(cnt * channels);
                for (keel::u32 ch = 0u; ch < channels; ++ch) {
                    keel::mem_copy(
                        out_planar.data() + keel::as<keel::usize>(ch) * cnt,
                        ce.chunk_planar_f32.data() + keel::as<keel::usize>(ch) * stride + local0,
                        cnt * sizeof(keel::f32)
                    );
                }
                out_frames = cnt;
                return true;
            }
        }
    }

    // 2. Decode an aligned 65,536-frame sliding chunk (or exact range if larger)
    const keel::u64 decode_start = (req_count <= kSlidingTileChunkFrames)
        ? ((frame0 / kSlidingTileChunkFrames) * kSlidingTileChunkFrames)
        : frame0;
    const keel::u64 decode_end = (req_count <= kSlidingTileChunkFrames)
        ? keel::min<keel::u64>(total_frames, keel::max(frame1, decode_start + kSlidingTileChunkFrames))
        : frame1;

    auto reader = rp.fs->openRead(rp.path.as_ref());
    if (!reader) {
        err_out = keel::String::from("Failed to open audio stream for tile read");
        return false;
    }
    keel::audiofile::AudioDecodeOptions dopts;
    dopts.start_frame = decode_start;
    dopts.end_frame = decode_end;
    dopts.read_metadata = false;
    dopts.layout = keel::audiofile::ChannelLayout::Planar;
    auto dec = keel::audiofile::decode_audio(*reader, dopts);
    if (!dec.is_ok()) {
        err_out = keel::String::from("Failed to decode audio tile");
        return false;
    }

    const keel::usize got_total = keel::as<keel::usize>(dec->frames);
    const auto f64s = dec->samples_f64();
    keel::Array<keel::f32> decoded_f32(f64s.size());
    for (keel::usize i = 0u; i < f64s.size(); ++i) {
        decoded_f32[i] = keel::as<keel::f32>(f64s[i]);
    }

    const keel::usize local0 = (frame0 > decode_start)
        ? keel::min<keel::usize>(keel::as<keel::usize>(frame0 - decode_start), got_total)
        : 0u;
    const keel::usize avail = (got_total > local0) ? (got_total - local0) : 0u;
    const keel::usize copy_cnt = keel::min<keel::usize>(avail, keel::as<keel::usize>(req_count));
    out_planar.resize(copy_cnt * channels);
    for (keel::u32 ch = 0u; ch < channels && ch < dec->channels; ++ch) {
        keel::mem_copy(
            out_planar.data() + keel::as<keel::usize>(ch) * copy_cnt,
            decoded_f32.data() + keel::as<keel::usize>(ch) * got_total + local0,
            copy_cnt * sizeof(keel::f32)
        );
    }
    out_frames = copy_cnt;

    if (req_count <= kSlidingTileChunkFrames && got_total > 0u) {
        keel::LockGuard<keel::Mutex> lk(mutex_);
        for (keel::usize i = 0u; i < files_.size(); ++i) {
            if (files_[i].key.matches(key)) {
                files_[i].chunk_start_frame = decode_start;
                files_[i].chunk_frame_count = dec->frames;
                files_[i].chunk_planar_f32 = keel::move(decoded_f32);
                break;
            }
        }
    }
    return true;
}

bool AudioInspectDriver::inspectPath(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const InspectPathRequest& req,
    InspectPathResponse& out_resp,
    keel::String& err_out
) {
    keel::unused(engine);
    CachedAudioEntry cached;
    if (!ensureAudioCached(rp, key, cached, err_out)) {
        return false;
    }

    const keel::u64 frames = cached.signal_meta.total_frames;
    const keel::u64 chs = cached.signal_meta.channels;

    if (req.path.empty()) {
        out_resp = InspectPathResponse{};
        out_resp.node_kind = InspectNodeKind::Signal;
        out_resp.read_only = true;
        out_resp.can_import_to_workspace = true;
        out_resp.children_can_import = true;
        out_resp.primary_column = InspectPrimaryColumn::Children;
        out_resp.signal_meta = cached.signal_meta.clone();

        out_resp.self_meta.name = keel::String::from(keel::path_basename(rp.path.as_ref()));
        out_resp.self_meta.class_name = keel::format("{} audio", cached.signal_meta.format_label);
        out_resp.self_meta.dtype = WireDType::Float64;
        out_resp.self_meta.kind = (chs > 1u) ? VarKind::Matrix : VarKind::Vector;
        out_resp.self_meta.dims.push_back(frames);
        out_resp.self_meta.dims.push_back(keel::max<keel::u64>(1u, chs));
        out_resp.self_meta.numel = frames * chs;
        out_resp.self_meta.bytes = key.file_size;
        out_resp.self_meta.can_drill = true;
        out_resp.self_meta.preview = keel::format(
            "{:.0f} Hz, {} ch, {:.2f} s ({})",
            cached.signal_meta.sample_rate_hz,
            cached.signal_meta.channels,
            cached.signal_meta.duration_sec,
            cached.signal_meta.encoding_label
        );

        WorkspaceVarEntry samples_child;
        samples_child.name = keel::String::from("Samples");
        samples_child.class_name = keel::String::from("double");
        samples_child.dtype = WireDType::Float64;
        samples_child.kind = (chs > 1u) ? VarKind::Matrix : VarKind::Vector;
        samples_child.step_kind = StepKind::ChildNode;
        samples_child.dims.push_back(frames);
        samples_child.dims.push_back(keel::max<keel::u64>(1u, chs));
        samples_child.numel = frames * chs;
        samples_child.bytes = frames * chs * sizeof(keel::f64);
        samples_child.can_drill = true;
        samples_child.preview = keel::format("<{}x{} double>", frames, keel::max<keel::u64>(1u, chs));
        out_resp.fields.push_back(keel::String::from("Samples"));
        out_resp.children.push_back(keel::move(samples_child));

        WorkspaceVarEntry meta_child = buildVarEntry("Metadata", cached.metadata_struct, VarStatsScope::None);
        meta_child.step_kind = StepKind::ChildNode;
        out_resp.fields.push_back(keel::String::from("Metadata"));
        out_resp.children.push_back(keel::move(meta_child));
        return true;
    }

    const keel::StringRef first_seg = stripStepPrefix(req.path[0u].field_name.as_ref());
    if (first_seg == "Samples" && req.path.size() == 1u) {
        out_resp = InspectPathResponse{};
        out_resp.node_kind = InspectNodeKind::MatrixOrScalar;
        out_resp.read_only = true;
        out_resp.can_import_to_workspace = true;
        out_resp.self_meta.name = keel::String::from("Samples");
        out_resp.self_meta.class_name = keel::String::from("double");
        out_resp.self_meta.dtype = WireDType::Float64;
        out_resp.self_meta.kind = (chs > 1u) ? VarKind::Matrix : VarKind::Vector;
        out_resp.self_meta.step_kind = StepKind::ChildNode;
        out_resp.self_meta.dims.push_back(frames);
        out_resp.self_meta.dims.push_back(keel::max<keel::u64>(1u, chs));
        out_resp.self_meta.numel = frames * chs;
        out_resp.self_meta.bytes = frames * chs * sizeof(keel::f64);
        out_resp.self_meta.can_drill = true;
        out_resp.self_meta.preview = keel::format("<{}x{} double>", frames, keel::max<keel::u64>(1u, chs));
        return true;
    }

    if (first_seg == "Metadata") {
        keel::Array<Value> owners;
        const keel::ArrayRef<InspectStep> rem(req.path.data() + 1u, req.path.size() - 1u);
        const Value* target = resolveSubValueSteps(&cached.metadata_struct, rem, owners, err_out);
        if (!target) {
            return false;
        }
        const keel::StringRef self_name = rem.empty() ? keel::StringRef("Metadata") : rem.back().field_name.as_ref();
        populateInspectPathFromValue(*target, self_name, req, out_resp);
        out_resp.read_only = true;
        out_resp.can_import_to_workspace = true;
        out_resp.children_can_import = (out_resp.node_kind == InspectNodeKind::StructScalar);
        return true;
    }

    err_out = keel::format("Unknown audio child node '{}'", first_seg);
    return false;
}

bool AudioInspectDriver::getVarShape(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const VarShapeRequest& req,
    VarShapeResponse& out_resp,
    keel::String& err_out
) {
    InspectPathRequest ireq;
    ireq.root = req.root.clone();
    ireq.path = req.path.clone();
    InspectPathResponse iresp;
    if (!inspectPath(engine, rp, key, ireq, iresp, err_out)) {
        return false;
    }
    out_resp.meta = keel::move(iresp.self_meta);
    return true;
}

bool AudioInspectDriver::getVarTile(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const VarTileRequest& req,
    VarTileResponse& out_resp,
    keel::String& err_out
) {
    keel::unused(engine);
    CachedAudioEntry cached;
    if (!ensureAudioCached(rp, key, cached, err_out)) {
        return false;
    }

    if (!req.path.empty()) {
        const keel::StringRef first_seg = stripStepPrefix(req.path[0u].field_name.as_ref());
        if (first_seg == "Metadata") {
            keel::Array<Value> owners;
            const keel::ArrayRef<InspectStep> rem(req.path.data() + 1u, req.path.size() - 1u);
            const Value* target = resolveSubValueSteps(&cached.metadata_struct, rem, owners, err_out);
            if (!target) {
                return false;
            }
            populateVarTileFromValue(*target, req, out_resp);
            return true;
        }
        if (first_seg != "Samples" || req.path.size() > 1u) {
            err_out = keel::format("Audio path '{}' is not a tileable matrix", first_seg);
            return false;
        }
    }

    const keel::u64 total_frames = cached.signal_meta.total_frames;
    const keel::u64 total_chs = keel::max<keel::u64>(1u, cached.signal_meta.channels);
    const Dims d(keel::as<keel::usize>(total_frames), keel::as<keel::usize>(total_chs));
    const SliceLayout lay = computeSliceLayout(d, req.slice, req.page);

    out_resp = VarTileResponse{};
    out_resp.class_name = keel::String::from("double");
    out_resp.dtype = WireDType::Float64;
    out_resp.dims.push_back(total_frames);
    out_resp.dims.push_back(total_chs);
    out_resp.total_rows = keel::as<keel::u64>(lay.total_rows);
    out_resp.total_cols = keel::as<keel::u64>(lay.total_cols);
    out_resp.total_pages = 1u;
    out_resp.page = 0u;
    out_resp.row0 = req.row0;
    out_resp.col0 = req.col0;

    if (lay.total_rows == 0u || lay.total_cols == 0u ||
        req.row0 >= out_resp.total_rows || req.col0 >= out_resp.total_cols ||
        req.rows == 0u || req.cols == 0u || cached.signal_meta.channels == 0u) {
        return true;
    }

    const bool transposed = (lay.norm.row_dim == 1u && lay.norm.col_dim == 0u);
    const keel::u64 r1 = keel::min<keel::u64>(out_resp.total_rows, req.row0 + req.rows);
    const keel::u64 c1 = keel::min<keel::u64>(out_resp.total_cols, req.col0 + req.cols);
    const keel::usize tr = keel::as<keel::usize>(r1 - req.row0);
    const keel::usize tc = keel::as<keel::usize>(c1 - req.col0);
    out_resp.tile_rows = keel::as<keel::u32>(tr);
    out_resp.tile_cols = keel::as<keel::u32>(tc);
    out_resp.raw_bytes.resize(tr * tc * sizeof(keel::f64));
    keel::f64* dst = reinterpret_cast<keel::f64*>(out_resp.raw_bytes.data());

    const keel::u64 frame0 = transposed ? req.col0 : req.row0;
    const keel::u64 frame1 = transposed ? c1 : r1;
    const keel::usize n_frames = keel::as<keel::usize>(frame1 - frame0);

    if (cached.has_full_planar) {
        const keel::usize tf = keel::as<keel::usize>(total_frames);
        for (keel::usize c = 0u; c < tc; ++c) {
            for (keel::usize r = 0u; r < tr; ++r) {
                const keel::usize f_idx = keel::as<keel::usize>(transposed ? (req.col0 + c) : (req.row0 + r));
                const keel::usize ch_idx = keel::as<keel::usize>(transposed ? (req.row0 + r) : (req.col0 + c));
                const keel::f32 s = cached.full_planar_f32[ch_idx * tf + f_idx];
                dst[c * tr + r] = keel::as<keel::f64>(s);
            }
        }
        return true;
    }

    keel::Array<keel::f32> tile_planar;
    keel::usize got_frames = 0u;
    if (!readLargeAudioFramesPlanarF32(
            rp, key, total_frames, cached.signal_meta.channels, frame0, frame1, tile_planar, got_frames, err_out)) {
        return false;
    }
    for (keel::usize c = 0u; c < tc; ++c) {
        for (keel::usize r = 0u; r < tr; ++r) {
            const keel::usize local_f = keel::as<keel::usize>(transposed ? c : r);
            const keel::usize ch_idx = keel::as<keel::usize>(transposed ? (req.row0 + r) : (req.col0 + c));
            if (local_f < got_frames && local_f < n_frames && ch_idx < cached.signal_meta.channels) {
                dst[c * tr + r] = keel::as<keel::f64>(tile_planar[ch_idx * got_frames + local_f]);
            } else {
                dst[c * tr + r] = 0.0;
            }
        }
    }
    return true;
}

bool AudioInspectDriver::getVarStats(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const VarStatsRequest& req,
    VarStatsResponse& out_resp,
    keel::String& err_out
) {
    keel::unused(engine);
    out_resp = VarStatsResponse{};
    if (req.scope == VarStatsScope::None) {
        return true;
    }

    CachedAudioEntry cached;
    if (!ensureAudioCached(rp, key, cached, err_out)) {
        return false;
    }

    if (!req.path.empty()) {
        const keel::StringRef first_seg = stripStepPrefix(req.path[0u].field_name.as_ref());
        if (first_seg == "Metadata") {
            keel::Array<Value> owners;
            const keel::ArrayRef<InspectStep> rem(req.path.data() + 1u, req.path.size() - 1u);
            const Value* target = resolveSubValueSteps(&cached.metadata_struct, rem, owners, err_out);
            if (!target) {
                return false;
            }
            out_resp.stats = computeVarStatsRange(*target, 0u, target->numel(), false, req.scope);
            return true;
        }
    }

    const keel::u64 total_frames = cached.signal_meta.total_frames;
    const keel::u32 chs = cached.signal_meta.channels;
    if (total_frames == 0u || chs == 0u) {
        return true;
    }

    if (cached.has_full_planar) {
        Value tmp = Value::matrixUninit(
            keel::as<keel::usize>(total_frames),
            keel::as<keel::usize>(chs),
            ValueType::SINGLE
        );
        keel::mem_copy(
            tmp.dataMut<keel::f32>(),
            cached.full_planar_f32.data(),
            cached.full_planar_f32.size() * sizeof(keel::f32)
        );
        out_resp.stats = computeVarStatsRange(tmp, 0u, tmp.numel(), false, req.scope);
        return true;
    }

    auto reader = rp.fs->openRead(rp.path.as_ref());
    if (!reader) return false;
    keel::audiofile::AudioDecodeOptions dopts;
    dopts.start_frame = 0u;
    dopts.end_frame = keel::min<keel::u64>(total_frames, kMaxStatsAudioFrames / keel::max<keel::u32>(1u, chs));
    dopts.read_metadata = false;
    dopts.layout = keel::audiofile::ChannelLayout::Planar;
    auto dec = keel::audiofile::decode_audio(*reader, dopts);
    if (!dec.is_ok() || dec->frames == 0u) {
        return true;
    }
    Value tmp = Value::matrixUninit(
        keel::as<keel::usize>(dec->frames),
        keel::as<keel::usize>(dec->channels),
        ValueType::DOUBLE
    );
    keel::mem_copy(tmp.dataMut<keel::f64>(), dec->samples_f64().data(), dec->samples_f64().size() * sizeof(keel::f64));
    out_resp.stats = computeVarStatsRange(tmp, 0u, tmp.numel(), false, req.scope);
    return true;
}

bool AudioInspectDriver::getSignalWindow(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const GetSignalWindowRequest& req,
    GetSignalWindowResponse& out_resp,
    keel::String& err_out
) {
    keel::unused(engine);
    CachedAudioEntry cached;
    if (!ensureAudioCached(rp, key, cached, err_out)) {
        return false;
    }

    const keel::u64 total_frames = cached.signal_meta.total_frames;
    const keel::u32 total_chs = cached.signal_meta.channels;
    out_resp = GetSignalWindowResponse{};
    out_resp.sample_rate_hz = cached.signal_meta.sample_rate_hz;
    out_resp.total_frames = total_frames;
    out_resp.total_channels = total_chs;
    out_resp.requested_channel = req.channel;

    if (total_frames == 0u || total_chs == 0u || req.start_frame >= total_frames) {
        out_resp.start_frame = keel::min(req.start_frame, total_frames);
        out_resp.frame_count = 0u;
        return true;
    }

    if (req.channel >= keel::as<keel::i32>(total_chs)) {
        err_out = keel::format("Audio channel index {} out of range (0..{})", req.channel, total_chs - 1u);
        return false;
    }

    const keel::u64 start = req.start_frame;
    const keel::u64 avail = total_frames - start;
    const keel::u64 wanted = (req.frame_count == 0u) ? avail : req.frame_count;
    const keel::u64 count = keel::min<keel::u64>(avail, keel::min<keel::u64>(wanted, kMaxSignalWindowFrames));
    const keel::u32 out_chs = (req.channel >= 0) ? 1u : total_chs;

    out_resp.start_frame = start;
    out_resp.frame_count = count;
    out_resp.returned_channels = out_chs;
    out_resp.planar_samples.resize(keel::as<keel::usize>(count) * out_chs);

    if (cached.has_full_planar) {
        const keel::usize tf = keel::as<keel::usize>(total_frames);
        const keel::usize sf = keel::as<keel::usize>(start);
        const keel::usize cf = keel::as<keel::usize>(count);
        if (req.channel >= 0) {
            const keel::usize ch = keel::as<keel::usize>(req.channel);
            keel::mem_copy(
                out_resp.planar_samples.data(),
                cached.full_planar_f32.data() + ch * tf + sf,
                cf * sizeof(keel::f32)
            );
        } else {
            for (keel::u32 ch = 0u; ch < total_chs; ++ch) {
                keel::mem_copy(
                    out_resp.planar_samples.data() + keel::as<keel::usize>(ch) * cf,
                    cached.full_planar_f32.data() + keel::as<keel::usize>(ch) * tf + sf,
                    cf * sizeof(keel::f32)
                );
            }
        }
        return true;
    }

    auto reader = rp.fs->openRead(rp.path.as_ref());
    if (!reader) {
        err_out = keel::String::from("Failed to open audio file for window read");
        return false;
    }

    keel::audiofile::AudioDecodeOptions dopts;
    dopts.start_frame = start;
    dopts.end_frame = start + count;
    dopts.read_metadata = false;
    dopts.layout = keel::audiofile::ChannelLayout::Planar;
    auto dec = keel::audiofile::decode_audio(*reader, dopts);
    if (!dec.is_ok()) {
        err_out = keel::String::from("Failed to decode requested audio window");
        return false;
    }

    const keel::usize got = keel::as<keel::usize>(dec->frames);
    out_resp.frame_count = dec->frames;
    out_resp.planar_samples.resize(got * out_chs);
    const auto src64 = dec->samples_f64();

    if (req.channel >= 0) {
        const keel::usize ch = keel::as<keel::usize>(req.channel);
        const keel::f64* src = src64.data() + ch * got;
        keel::f32* dst = out_resp.planar_samples.data();
        for (keel::usize f = 0u; f < got; ++f) {
            dst[f] = keel::as<keel::f32>(src[f]);
        }
    } else {
        for (keel::u32 ch = 0u; ch < total_chs; ++ch) {
            const keel::f64* src = src64.data() + keel::as<keel::usize>(ch) * got;
            keel::f32* dst = out_resp.planar_samples.data() + keel::as<keel::usize>(ch) * got;
            for (keel::usize f = 0u; f < got; ++f) {
                dst[f] = keel::as<keel::f32>(src[f]);
            }
        }
    }
    return true;
}

bool AudioInspectDriver::importNode(
    Engine& engine,
    const FsContext::ResolvedPath& rp,
    const DataFileStatKey& key,
    const ImportInspectedNodeRequest& req,
    ImportInspectedNodeResponse& out_resp
) {
    out_resp = ImportInspectedNodeResponse{};

    CachedAudioEntry cached;
    keel::String err;
    if (!ensureAudioCached(rp, key, cached, err)) {
        out_resp.ok = false;
        out_resp.error_msg = keel::move(err);
        return false;
    }

    const keel::String stem_id = sanitizeImportIdentifier(keel::path_stem(rp.path.as_ref()), "audio");

    if (!req.path.empty()) {
        const keel::StringRef first_seg = stripStepPrefix(req.path[0u].field_name.as_ref());
        if (first_seg == "Metadata") {
            keel::Array<Value> owners;
            const keel::ArrayRef<InspectStep> rem(req.path.data() + 1u, req.path.size() - 1u);
            const Value* target = resolveSubValueSteps(&cached.metadata_struct, rem, owners, err);
            if (!target) {
                out_resp.ok = false;
                out_resp.error_msg = keel::move(err);
                return false;
            }
            keel::String default_nm = rem.empty()
                ? keel::format("{}_info", stem_id)
                : sanitizeImportIdentifier(rem.back().field_name.as_ref(), stem_id.as_ref());
            const keel::String dst_nm = req.target_var_name.empty()
                ? keel::move(default_nm)
                : sanitizeImportIdentifier(req.target_var_name.as_ref(), default_nm.as_ref());
            Value copy = *target;
            engine.setVariable(dst_nm.as_ref(), keel::move(copy));
            out_resp.ok = true;
            out_resp.imported_vars.push_back(dst_nm.clone());
            out_resp.status_msg = keel::format("Imported '{}' from '{}'", dst_nm, keel::path_basename(rp.path.as_ref()));
            return true;
        }
        if (first_seg != "Samples") {
            out_resp.ok = false;
            out_resp.error_msg = keel::format("Unknown audio child node '{}'", first_seg);
            return false;
        }
    }

    const keel::u64 total_frames = cached.signal_meta.total_frames;
    const keel::u32 total_chs = cached.signal_meta.channels;
    if (req.channel >= keel::as<keel::i32>(total_chs)) {
        out_resp.ok = false;
        out_resp.error_msg = keel::format("Channel index {} out of range", req.channel);
        return false;
    }

    const keel::u64 start = req.has_frame_range ? keel::min(req.start_frame, total_frames) : 0u;
    const keel::u64 avail = total_frames - start;
    const keel::u64 count = req.has_frame_range
        ? ((req.frame_count > 0u) ? keel::min(avail, req.frame_count) : avail)
        : avail;
    const keel::usize out_chs = (req.channel >= 0) ? 1u : keel::as<keel::usize>(keel::max<keel::u32>(1u, total_chs));

    Value mat;
    if (count == 0u || total_chs == 0u) {
        mat = Value::matrix(0u, out_chs, ValueType::DOUBLE, engine.allocator());
    } else if (cached.has_full_planar) {
        const keel::usize tf = keel::as<keel::usize>(total_frames);
        const keel::usize sf = keel::as<keel::usize>(start);
        const keel::usize cf = keel::as<keel::usize>(count);
        mat = Value::matrixUninit(cf, out_chs, ValueType::DOUBLE, engine.allocator());
        keel::f64* dst = mat.dataMut<keel::f64>();
        if (req.channel >= 0) {
            const keel::usize ch = keel::as<keel::usize>(req.channel);
            const keel::f32* src = cached.full_planar_f32.data() + ch * tf + sf;
            for (keel::usize f = 0u; f < cf; ++f) dst[f] = keel::as<keel::f64>(src[f]);
        } else {
            for (keel::usize ch = 0u; ch < out_chs; ++ch) {
                const keel::f32* src = cached.full_planar_f32.data() + ch * tf + sf;
                keel::f64* col_dst = dst + ch * cf;
                for (keel::usize f = 0u; f < cf; ++f) col_dst[f] = keel::as<keel::f64>(src[f]);
            }
        }
    } else {
        keel::UniquePtr<keel::ByteReader> reader;
        try {
            reader = rp.fs->openRead(rp.path.as_ref());
        } catch (...) {
        }
        if (!reader) {
            out_resp.ok = false;
            out_resp.error_msg = keel::String::from("Failed to open audio file for workspace import");
            return false;
        }
        keel::audiofile::AudioDecodeOptions dopts;
        dopts.start_frame = start;
        dopts.end_frame = start + count;
        dopts.read_metadata = false;
        dopts.layout = keel::audiofile::ChannelLayout::Planar;
        auto dec = keel::audiofile::decode_audio(*reader, dopts);
        if (!dec.is_ok()) {
            out_resp.ok = false;
            out_resp.error_msg = keel::String::from("Failed to decode audio samples for workspace import");
            return false;
        }
        const keel::usize got = keel::as<keel::usize>(dec->frames);
        mat = Value::matrixUninit(got, out_chs, ValueType::DOUBLE, engine.allocator());
        keel::f64* dst = mat.dataMut<keel::f64>();
        const auto src64 = dec->samples_f64();
        if (req.channel >= 0) {
            const keel::usize ch = keel::as<keel::usize>(req.channel);
            keel::mem_copy(dst, src64.data() + ch * got, got * sizeof(keel::f64));
        } else {
            keel::mem_copy(dst, src64.data(), got * out_chs * sizeof(keel::f64));
        }
    }

    keel::String base_name;
    if (!req.target_var_name.empty()) {
        base_name = sanitizeImportIdentifier(req.target_var_name.as_ref(), stem_id.as_ref());
    } else {
        base_name = stem_id.clone();
        if (req.channel >= 0) {
            keel::format_into(base_name, "_ch{}", req.channel + 1);
        }
        if (req.has_frame_range) {
            base_name.append("_sel");
        }
    }
    const keel::String fs_name = keel::format("{}_Fs", base_name);

    engine.setVariable(base_name.as_ref(), keel::move(mat));
    engine.setVariable(fs_name.as_ref(), Value::scalar(cached.signal_meta.sample_rate_hz));

    out_resp.ok = true;
    out_resp.imported_vars.push_back(base_name.clone());
    out_resp.imported_vars.push_back(fs_name.clone());
    out_resp.status_msg = keel::format(
        "Loaded '{}' and '{}' from '{}'",
        base_name,
        fs_name,
        keel::path_basename(rp.path.as_ref())
    );
    return true;
}

} // namespace numkit::ide
