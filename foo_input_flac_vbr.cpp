#include <SDK/foobar2000.h>
#include <FLAC/stream_decoder.h>

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

DECLARE_COMPONENT_VERSION(
    "FLAC Dynamic Bitrate Decoder",
    "1.0.0",
    "Native 64-bit FLAC input component with real-time dynamic VBR bitrate reporting for foobar2000 v2.x.\n"
    "Powered by official libFLAC 1.5.0."
);

VALIDATE_COMPONENT_FILENAME("foo_input_flac_vbr.dll");

namespace {

static GUID flac_picture_type_to_fb2k(FLAC__StreamMetadata_Picture_Type type) {
    switch (type) {
    case FLAC__STREAM_METADATA_PICTURE_TYPE_FRONT_COVER: return album_art_ids::cover_front;
    case FLAC__STREAM_METADATA_PICTURE_TYPE_BACK_COVER:  return album_art_ids::cover_back;
    case FLAC__STREAM_METADATA_PICTURE_TYPE_MEDIA:       return album_art_ids::disc;
    case FLAC__STREAM_METADATA_PICTURE_TYPE_ARTIST:
    case FLAC__STREAM_METADATA_PICTURE_TYPE_LEAD_ARTIST: return album_art_ids::artist;
    case FLAC__STREAM_METADATA_PICTURE_TYPE_FILE_ICON_STANDARD:
    case FLAC__STREAM_METADATA_PICTURE_TYPE_FILE_ICON:   return album_art_ids::icon;
    default:                                             return pfc::guid_null;
    }
}

struct flac_art_entry {
    GUID type_id;
    std::vector<t_uint8> bytes;
};

class input_flac_vbr : public input_stubs {
public:
    input_flac_vbr() = default;

    ~input_flac_vbr() {
        close_decoder();
    }

    void open(service_ptr_t<file> p_filehint, const char* p_path, t_input_open_reason p_reason, abort_callback& p_abort) {
        if (p_reason == input_open_info_write) {
            throw exception_tagging_unsupported();
        }
        m_file = p_filehint;
        input_open_file_helper(m_file, p_path, p_reason, p_abort);
        m_abort = &p_abort;

        open_and_parse_metadata(p_abort);
    }

    void get_info(file_info& p_info, abort_callback& p_abort) {
        m_abort = &p_abort;
        if (!m_has_streaminfo) {
            open_and_parse_metadata(p_abort);
        }

        const double length_sec = (m_sample_rate > 0 && m_total_samples > 0)
            ? static_cast<double>(m_total_samples) / static_cast<double>(m_sample_rate)
            : 0.0;

        if (length_sec > 0.0) {
            p_info.set_length(length_sec);
        }

        p_info.info_set("codec", "FLAC");
        p_info.info_set("encoding", "lossless");
        p_info.info_set_int("samplerate", m_sample_rate);
        p_info.info_set_int("channels", m_channels);
        p_info.info_set_int("bitspersample", m_bps);
        if (m_bps >= 32) {
            p_info.info_set("bitspersample_extra", "fixed-point");
        }
        if (!m_vendor.empty()) {
            p_info.info_set("tool", m_vendor.c_str());
        }

        t_filesize fsize = m_file->get_size(p_abort);
        if (fsize != filesize_invalid && length_sec > 0.0) {
            t_uint64 audio_bytes = (fsize > m_audio_start_pos) ? (fsize - m_audio_start_pos) : fsize;
            t_int64 avg_kbps = static_cast<t_int64>((static_cast<double>(audio_bytes) * 8.0 / length_sec + 500.0) / 1000.0);
            if (avg_kbps > 0) {
                p_info.info_set_bitrate(avg_kbps);
            }
        }

        replaygain_info rg = p_info.get_replaygain();
        bool has_rg = false;

        for (const auto& kv : m_tags) {
            const char* k = kv.first.c_str();
            const char* v = kv.second.c_str();
            if (stricmp_utf8(k, "REPLAYGAIN_TRACK_GAIN") == 0) {
                rg.set_track_gain_text(v); has_rg = true;
            } else if (stricmp_utf8(k, "REPLAYGAIN_TRACK_PEAK") == 0) {
                rg.set_track_peak_text(v); has_rg = true;
            } else if (stricmp_utf8(k, "REPLAYGAIN_ALBUM_GAIN") == 0) {
                rg.set_album_gain_text(v); has_rg = true;
            } else if (stricmp_utf8(k, "REPLAYGAIN_ALBUM_PEAK") == 0) {
                rg.set_album_peak_text(v); has_rg = true;
            } else {
                p_info.meta_add(k, v);
            }
        }
        if (has_rg) {
            p_info.set_replaygain(rg);
        }
    }

    t_filestats2 get_stats2(unsigned f, abort_callback& a) {
        return m_file->get_stats2_(f, a);
    }

    t_filestats get_file_stats(abort_callback& p_abort) {
        return m_file->get_stats(p_abort);
    }

    void decode_initialize(unsigned /*p_flags*/, abort_callback& p_abort) {
        m_abort = &p_abort;
        if (!m_dec) {
            open_and_parse_metadata(p_abort);
        } else {
            FLAC__stream_decoder_reset(m_dec);
            m_file->seek(0, p_abort);
            if (!FLAC__stream_decoder_process_until_end_of_metadata(m_dec)) {
                throw exception_io_data("FLAC metadata parse failed");
            }
        }
        reset_dynamic_bitrate();
    }

    bool decode_run(audio_chunk& p_chunk, abort_callback& p_abort) {
        p_abort.check();
        m_abort = &p_abort;
        if (!m_dec) return false;

        m_frame_ready = false;
        m_frame_samples = 0;
        m_decode_error = false;

        while (!m_frame_ready) {
            p_abort.check();
            FLAC__StreamDecoderState st = FLAC__stream_decoder_get_state(m_dec);
            if (st == FLAC__STREAM_DECODER_END_OF_STREAM) {
                return false;
            }
            if (!FLAC__stream_decoder_process_single(m_dec)) {
                if (FLAC__stream_decoder_get_state(m_dec) == FLAC__STREAM_DECODER_END_OF_STREAM) {
                    return false;
                }
                throw exception_io_data("FLAC frame decoding failed");
            }
            if (!m_frame_ready) {
                st = FLAC__stream_decoder_get_state(m_dec);
                if (st == FLAC__STREAM_DECODER_END_OF_STREAM) {
                    return false;
                }
            }
        }

        // Update real-time dynamic VBR bitrate (~0.25s smoothing window)
        m_dyn_samples += m_frame_samples;
        if (m_sample_rate > 0 && m_dyn_samples >= (m_sample_rate / 4)) {
            FLAC__uint64 cur_pos = 0;
            if (FLAC__stream_decoder_get_decode_position(m_dec, &cur_pos) && cur_pos > m_dyn_last_pos) {
                const double sec = static_cast<double>(m_dyn_samples) / static_cast<double>(m_sample_rate);
                const FLAC__uint64 delta_bytes = cur_pos - m_dyn_last_pos;
                const t_int64 kbps = static_cast<t_int64>((static_cast<double>(delta_bytes) * 8.0 / sec + 500.0) / 1000.0);
                if (kbps > 0) {
                    m_dyn_bitrate = kbps;
                    m_dyn_dirty = true;
                }
                m_dyn_last_pos = cur_pos;
                m_dyn_samples = 0;
            }
        }

        const unsigned ch_mask = audio_chunk::g_guess_channel_config(m_frame_channels);
        p_chunk.set_data(
            m_sample_buf.get_ptr(),
            m_frame_samples,
            m_frame_channels,
            m_frame_sample_rate,
            ch_mask
        );
        return true;
    }

    void decode_seek(double p_seconds, abort_callback& p_abort) {
        p_abort.check();
        m_abort = &p_abort;
        if (!m_dec) {
            open_and_parse_metadata(p_abort);
        }
        m_file->ensure_seekable();

        FLAC__uint64 target = static_cast<FLAC__uint64>(audio_math::time_to_samples(p_seconds, m_sample_rate));
        if (m_total_samples > 0 && target > m_total_samples) {
            target = m_total_samples;
        }
        if (!FLAC__stream_decoder_seek_absolute(m_dec, target)) {
            FLAC__stream_decoder_flush(m_dec);
            throw exception_io_data("FLAC seek failed");
        }
        reset_dynamic_bitrate();
    }

    bool decode_can_seek() {
        return m_file.is_valid() && m_file->can_seek();
    }

    bool decode_get_dynamic_info(file_info& p_out, double& p_timestamp_delta) {
        if (!m_dyn_dirty || m_dyn_bitrate <= 0) {
            return false;
        }
        p_out.info_set_bitrate_vbr(m_dyn_bitrate);
        p_timestamp_delta = 0.0;
        m_dyn_dirty = false;
        return true;
    }

    bool decode_get_dynamic_info_track(file_info& /*p_out*/, double& /*p_timestamp_delta*/) { return false; }
    void decode_on_idle(abort_callback& p_abort) { m_file->on_idle(p_abort); }

    void retag(const file_info& /*p_info*/, abort_callback& /*p_abort*/) {
        throw exception_tagging_unsupported();
    }

    void remove_tags(abort_callback& /*p_abort*/) {
        throw exception_tagging_unsupported();
    }

    static bool g_is_our_content_type(const char* p_content_type) {
        return p_content_type && (stricmp_utf8(p_content_type, "audio/flac") == 0 || stricmp_utf8(p_content_type, "audio/x-flac") == 0);
    }

    static bool g_is_our_path(const char* /*p_path*/, const char* p_extension) {
        return stricmp_utf8(p_extension, "flac") == 0;
    }

    static const char* g_get_name() { return "FLAC Dynamic Bitrate Decoder"; }

    static const GUID g_get_guid() {
        static const GUID guid_input_flac_vbr = {
            0x4b91e2a7, 0x8c31, 0x4f09, { 0xa5, 0x19, 0x73, 0x2c, 0x8d, 0x41, 0x6e, 0x3b }
        };
        return guid_input_flac_vbr;
    }

private:
    static FLAC__StreamDecoderReadStatus cb_read(const FLAC__StreamDecoder*, FLAC__byte buffer[], size_t* bytes, void* client_data) {
        auto* self = static_cast<input_flac_vbr*>(client_data);
        if (!self || !self->m_file.is_valid() || !self->m_abort) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        if (*bytes == 0) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        try {
            t_size got = self->m_file->read(buffer, *bytes, *self->m_abort);
            *bytes = got;
            return (got == 0) ? FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM : FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
        } catch (...) {
            return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        }
    }

    static FLAC__StreamDecoderSeekStatus cb_seek(const FLAC__StreamDecoder*, FLAC__uint64 absolute_byte_offset, void* client_data) {
        auto* self = static_cast<input_flac_vbr*>(client_data);
        if (!self || !self->m_file.is_valid() || !self->m_abort) return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
        if (!self->m_file->can_seek()) return FLAC__STREAM_DECODER_SEEK_STATUS_UNSUPPORTED;
        try {
            self->m_file->seek(absolute_byte_offset, *self->m_abort);
            return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
        } catch (...) {
            return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
        }
    }

    static FLAC__StreamDecoderTellStatus cb_tell(const FLAC__StreamDecoder*, FLAC__uint64* absolute_byte_offset, void* client_data) {
        auto* self = static_cast<input_flac_vbr*>(client_data);
        if (!self || !self->m_file.is_valid() || !self->m_abort) return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
        try {
            *absolute_byte_offset = self->m_file->get_position(*self->m_abort);
            return FLAC__STREAM_DECODER_TELL_STATUS_OK;
        } catch (...) {
            return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
        }
    }

    static FLAC__StreamDecoderLengthStatus cb_length(const FLAC__StreamDecoder*, FLAC__uint64* stream_length, void* client_data) {
        auto* self = static_cast<input_flac_vbr*>(client_data);
        if (!self || !self->m_file.is_valid() || !self->m_abort) return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
        try {
            t_filesize sz = self->m_file->get_size(*self->m_abort);
            if (sz == filesize_invalid) return FLAC__STREAM_DECODER_LENGTH_STATUS_UNSUPPORTED;
            *stream_length = sz;
            return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
        } catch (...) {
            return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
        }
    }

    static FLAC__bool cb_eof(const FLAC__StreamDecoder*, void* client_data) {
        auto* self = static_cast<input_flac_vbr*>(client_data);
        if (!self || !self->m_file.is_valid() || !self->m_abort) return true;
        try {
            t_filesize sz = self->m_file->get_size(*self->m_abort);
            if (sz == filesize_invalid) return false;
            return self->m_file->get_position(*self->m_abort) >= sz;
        } catch (...) {
            return true;
        }
    }

    static FLAC__StreamDecoderWriteStatus cb_write(const FLAC__StreamDecoder*, const FLAC__Frame* frame, const FLAC__int32* const buffer[], void* client_data) {
        auto* self = static_cast<input_flac_vbr*>(client_data);
        if (!self || !frame) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;

        const unsigned blocksize = frame->header.blocksize;
        const unsigned channels  = frame->header.channels;
        const unsigned bps       = frame->header.bits_per_sample;
        if (blocksize == 0 || channels == 0 || bps == 0) {
            return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
        }

        const double scale = 1.0 / static_cast<double>(1ULL << (bps - 1));
        self->m_sample_buf.set_size(static_cast<size_t>(blocksize) * channels);
        audio_sample* dst = self->m_sample_buf.get_ptr();

        for (unsigned i = 0; i < blocksize; ++i) {
            for (unsigned ch = 0; ch < channels; ++ch) {
                dst[i * channels + ch] = static_cast<audio_sample>(static_cast<double>(buffer[ch][i]) * scale);
            }
        }

        self->m_frame_samples     = blocksize;
        self->m_frame_channels    = channels;
        self->m_frame_sample_rate = frame->header.sample_rate;
        self->m_frame_ready       = true;
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    }

    static void cb_metadata(const FLAC__StreamDecoder*, const FLAC__StreamMetadata* metadata, void* client_data) {
        auto* self = static_cast<input_flac_vbr*>(client_data);
        if (!self || !metadata) return;

        if (metadata->type == FLAC__METADATA_TYPE_STREAMINFO) {
            self->m_sample_rate   = metadata->data.stream_info.sample_rate;
            self->m_channels      = metadata->data.stream_info.channels;
            self->m_bps           = metadata->data.stream_info.bits_per_sample;
            self->m_total_samples = metadata->data.stream_info.total_samples;
            self->m_has_streaminfo = true;
        } else if (metadata->type == FLAC__METADATA_TYPE_VORBIS_COMMENT) {
            const auto& vc = metadata->data.vorbis_comment;
            if (vc.vendor_string.entry && vc.vendor_string.length > 0) {
                self->m_vendor.assign(reinterpret_cast<const char*>(vc.vendor_string.entry), vc.vendor_string.length);
            }
            self->m_tags.clear();
            for (FLAC__uint32 i = 0; i < vc.num_comments; ++i) {
                const auto& c = vc.comments[i];
                if (!c.entry || c.length == 0) continue;
                std::string s(reinterpret_cast<const char*>(c.entry), c.length);
                size_t eq = s.find('=');
                if (eq != std::string::npos && eq > 0) {
                    self->m_tags.emplace_back(s.substr(0, eq), s.substr(eq + 1));
                }
            }
        }
    }

    static void cb_error(const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus /*status*/, void* client_data) {
        auto* self = static_cast<input_flac_vbr*>(client_data);
        if (self) self->m_decode_error = true;
    }

    void open_and_parse_metadata(abort_callback& p_abort) {
        close_decoder();
        m_has_streaminfo = false;
        m_tags.clear();
        m_vendor.clear();

        m_file->seek(0, p_abort);
        m_dec = FLAC__stream_decoder_new();
        if (!m_dec) {
            throw std::bad_alloc();
        }
        FLAC__stream_decoder_set_metadata_respond(m_dec, FLAC__METADATA_TYPE_STREAMINFO);
        FLAC__stream_decoder_set_metadata_respond(m_dec, FLAC__METADATA_TYPE_VORBIS_COMMENT);

        FLAC__StreamDecoderInitStatus st = FLAC__stream_decoder_init_stream(
            m_dec,
            &cb_read, &cb_seek, &cb_tell, &cb_length, &cb_eof,
            &cb_write, &cb_metadata, &cb_error,
            this
        );
        if (st != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
            close_decoder();
            throw exception_io_unsupported_format();
        }
        if (!FLAC__stream_decoder_process_until_end_of_metadata(m_dec) || !m_has_streaminfo) {
            close_decoder();
            throw exception_io_unsupported_format();
        }
        FLAC__uint64 pos = 0;
        if (FLAC__stream_decoder_get_decode_position(m_dec, &pos)) {
            m_audio_start_pos = pos;
        }
        reset_dynamic_bitrate();
    }

    void reset_dynamic_bitrate() {
        FLAC__uint64 pos = 0;
        if (m_dec && FLAC__stream_decoder_get_decode_position(m_dec, &pos)) {
            m_dyn_last_pos = pos;
        } else {
            m_dyn_last_pos = m_audio_start_pos;
        }
        m_dyn_samples = 0;
        m_dyn_bitrate = 0;
        m_dyn_dirty = false;
    }

    void close_decoder() {
        if (m_dec) {
            FLAC__stream_decoder_finish(m_dec);
            FLAC__stream_decoder_delete(m_dec);
            m_dec = nullptr;
        }
    }

    service_ptr_t<file> m_file;
    abort_callback* m_abort = nullptr;
    FLAC__StreamDecoder* m_dec = nullptr;

    bool m_has_streaminfo = false;
    unsigned m_sample_rate = 0;
    unsigned m_channels = 0;
    unsigned m_bps = 0;
    FLAC__uint64 m_total_samples = 0;
    FLAC__uint64 m_audio_start_pos = 0;
    std::string m_vendor;
    std::vector<std::pair<std::string, std::string>> m_tags;

    pfc::array_t<audio_sample> m_sample_buf;
    unsigned m_frame_samples = 0;
    unsigned m_frame_channels = 0;
    unsigned m_frame_sample_rate = 0;
    bool m_frame_ready = false;
    bool m_decode_error = false;

    FLAC__uint64 m_dyn_last_pos = 0;
    t_uint64 m_dyn_samples = 0;
    t_int64 m_dyn_bitrate = 0;
    bool m_dyn_dirty = false;
};

// Embedded FLAC PICTURE block extractor so artwork displays identically to standard input
class album_art_extractor_instance_flac_vbr : public album_art_extractor_instance {
public:
    album_art_extractor_instance_flac_vbr(std::vector<flac_art_entry>&& entries)
        : m_entries(std::move(entries)) {}

    album_art_data_ptr query(const GUID& p_what, abort_callback& /*p_abort*/) override {
        for (const auto& e : m_entries) {
            if (e.type_id == p_what && !e.bytes.empty()) {
                return album_art_data_impl::g_create(e.bytes.data(), e.bytes.size());
            }
        }
        throw exception_album_art_not_found();
    }

private:
    std::vector<flac_art_entry> m_entries;
};

class album_art_extractor_flac_vbr : public album_art_extractor_v2 {
public:
    bool is_our_path(const char* /*p_path*/, const char* p_extension) override {
        return input_flac_vbr::g_is_our_path(nullptr, p_extension);
    }

    album_art_extractor_instance_ptr open(file_ptr p_filehint, const char* p_path, abort_callback& p_abort) override {
        file_ptr f = p_filehint;
        if (f.is_empty()) {
            filesystem::g_open_read(f, p_path, p_abort);
        }
        f->seek(0, p_abort);

        struct art_ctx {
            file_ptr file;
            abort_callback* abort;
            std::vector<flac_art_entry> entries;
        } ctx{ f, &p_abort, {} };

        auto r_cb = [](const FLAC__StreamDecoder*, FLAC__byte buf[], size_t* bytes, void* cd) -> FLAC__StreamDecoderReadStatus {
            auto* c = static_cast<art_ctx*>(cd);
            try {
                t_size got = c->file->read(buf, *bytes, *c->abort);
                *bytes = got;
                return got == 0 ? FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM : FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
            } catch (...) { return FLAC__STREAM_DECODER_READ_STATUS_ABORT; }
        };
        auto w_cb = [](const FLAC__StreamDecoder*, const FLAC__Frame*, const FLAC__int32* const[], void*) -> FLAC__StreamDecoderWriteStatus {
            return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
        };
        auto m_cb = [](const FLAC__StreamDecoder*, const FLAC__StreamMetadata* md, void* cd) {
            auto* c = static_cast<art_ctx*>(cd);
            if (md && md->type == FLAC__METADATA_TYPE_PICTURE) {
                const auto& pic = md->data.picture;
                GUID gid = flac_picture_type_to_fb2k(pic.type);
                if (gid != pfc::guid_null && pic.data && pic.data_length > 0) {
                    flac_art_entry ent;
                    ent.type_id = gid;
                    ent.bytes.assign(pic.data, pic.data + pic.data_length);
                    c->entries.push_back(std::move(ent));
                }
            }
        };
        auto e_cb = [](const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void*) {};

        FLAC__StreamDecoder* dec = FLAC__stream_decoder_new();
        if (!dec) throw std::bad_alloc();
        FLAC__stream_decoder_set_metadata_ignore_all(dec);
        FLAC__stream_decoder_set_metadata_respond(dec, FLAC__METADATA_TYPE_PICTURE);

        if (FLAC__stream_decoder_init_stream(dec, r_cb, nullptr, nullptr, nullptr, nullptr, w_cb, m_cb, e_cb, &ctx) == FLAC__STREAM_DECODER_INIT_STATUS_OK) {
            FLAC__stream_decoder_process_until_end_of_metadata(dec);
        }
        FLAC__stream_decoder_finish(dec);
        FLAC__stream_decoder_delete(dec);

        if (ctx.entries.empty()) {
            throw exception_album_art_not_found();
        }
        return fb2k::service_new<album_art_extractor_instance_flac_vbr>(std::move(ctx.entries));
    }

    GUID get_guid() override {
        return input_flac_vbr::g_get_guid();
    }
};

static input_singletrack_factory_t<input_flac_vbr> g_input_flac_vbr_factory;
static service_factory_single_t<album_art_extractor_flac_vbr> g_album_art_extractor_flac_vbr_factory;

} // namespace
