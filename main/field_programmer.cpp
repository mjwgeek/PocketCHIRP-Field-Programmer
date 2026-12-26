#include "field_programmer.h"
#include "usb_bridge.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>
#include <utility>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"

static const char *TAG = "pc_field";
static const char *IMAGE_TMP = "/spiffs/image.tmp";
static const char *IMAGE_BIN = "/spiffs/image.bin";
static const char *IMAGE_META = "/spiffs/image.meta";
static const char *WRITE_RECIPE_BIN = "/spiffs/write.recipe";
static const char *READ_RECIPE_BIN = "/spiffs/read.recipe";
static const char *READ_CAPTURE_TMP = "/spiffs/read.capture.tmp";
static const char *READ_CAPTURE_BIN = "/spiffs/read.capture";
static const char *IMAGE_LAYOUT_BIN = "/spiffs/image.layout";
static const char *READ_MAP_BIN = "/spiffs/read.map";
static const char *WRITE_MAP_BIN = "/spiffs/write.map";

namespace {
#pragma pack(push,1)
struct ImageMeta {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t size;
    uint32_t crc32;
};
struct RecipeHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t payload_size;
    uint32_t image_size;
    uint32_t image_crc32;
};
struct EventHeader {
    uint8_t type;       // 1 TX literal, 2 RX event, 3 serial line, 4 DTR/RTS
    uint16_t len;
    uint32_t delay_ms;
};
struct ImageLayout {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t image_size;
    uint32_t raw_size;
    uint32_t metadata_crc32;
};
struct ReadMapHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t entry_count;
    uint32_t image_size;
    uint32_t raw_size;
    uint32_t taught_capture_size;
    uint32_t metadata_crc32;
};
struct ReadMapEntry {
    uint32_t capture_offset;
    uint32_t image_offset;
    uint32_t length;
};
struct WriteMapHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t patch_count;
    uint32_t checksum_count;
    uint32_t image_size;
    uint32_t raw_size;
    uint32_t metadata_crc32;
    uint32_t taught_tx_events;
    uint32_t mapped_raw_bytes;
};
struct WriteMapPatch {
    uint32_t tx_index;
    uint32_t packet_offset;
    uint32_t image_offset;
    uint32_t length;
};
struct WriteChecksumRule {
    uint32_t tx_index;
    uint16_t start_offset;
    uint16_t output_offset;
    uint8_t algorithm;
    uint8_t width;
    uint8_t endian;
    uint8_t reserved;
};
#pragma pack(pop)

constexpr uint32_t IMAGE_MAGIC = 0x50434649;      // "IFCP"
constexpr uint32_t WRITE_RECIPE_MAGIC = 0x50434652; // "RFCP"
constexpr uint32_t READ_RECIPE_MAGIC  = 0x50435252; // "RRCP"
constexpr uint32_t IMAGE_LAYOUT_MAGIC = 0x50434C59;    // "YLCP"
constexpr uint32_t READ_MAP_MAGIC = 0x50434D52;        // "RMCP"
constexpr uint32_t WRITE_MAP_MAGIC = 0x50434D57;       // "WMCP"
constexpr uint16_t FORMAT_VERSION = 2;
constexpr uint16_t MAP_FORMAT_VERSION = 1;
constexpr uint16_t RECIPE_FLAG_DIRECT_IMAGE_RX = 0x0001;
constexpr size_t MAX_RECIPE_BYTES = 1536 * 1024;
constexpr uint32_t REPLAY_RX_TIMEOUT_MS = 5000;
constexpr uint8_t WRITE_CSUM_SUM8 = 1;
constexpr uint8_t WRITE_CSUM_NEG_SUM8 = 2;
constexpr uint8_t WRITE_CSUM_XOR8 = 3;
constexpr uint8_t WRITE_CSUM_CRC16_CCITT_FALSE = 4;
constexpr uint8_t WRITE_CSUM_CRC16_XMODEM = 5;
constexpr uint8_t WRITE_CSUM_CRC16_MODBUS = 6;

enum class RecordMode : uint8_t { NONE=0, READ=1, WRITE=2 };
enum class ReplayMode : uint8_t { NONE=0, READ=1, WRITE=2 };

SemaphoreHandle_t lock = nullptr;
StreamBufferHandle_t replay_rx = nullptr;
std::vector<uint8_t> record_buf;
std::atomic<RecordMode> record_mode{RecordMode::NONE};
std::atomic<ReplayMode> replay_mode{ReplayMode::NONE};
int64_t last_event_us = 0;

uint32_t staged_size = 0;
uint32_t staged_crc = 0;
uint32_t staged_written = 0;
uint32_t staged_raw_size = 0;
FILE *staged_file = nullptr;

uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

uint32_t file_crc32(const char *path, uint32_t *size_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t buf[1024];
    uint32_t crc = 0;
    uint32_t total = 0;
    while (true) {
        const size_t n = fread(buf, 1, sizeof(buf), f);
        if (n) {
            crc = crc32_update(crc, buf, n);
            total += static_cast<uint32_t>(n);
        }
        if (n < sizeof(buf)) break;
    }
    fclose(f);
    if (size_out) *size_out = total;
    return crc;
}

bool load_image_meta(ImageMeta *m)
{
    if (!m) return false;
    FILE *f = fopen(IMAGE_META, "rb");
    if (!f) return false;
    const bool ok = fread(m, 1, sizeof(*m), f) == sizeof(*m);
    fclose(f);
    return ok && m->magic == IMAGE_MAGIC && m->version <= FORMAT_VERSION;
}

bool load_read_map(ReadMapHeader *h, std::vector<ReadMapEntry> &entries);
bool load_write_map(
        WriteMapHeader *h,
        std::vector<WriteMapPatch> &patches,
        std::vector<WriteChecksumRule> &checksums);

bool recipe_valid(const char *path, uint32_t magic, uint32_t *size_out=nullptr, uint16_t *flags_out=nullptr)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    RecipeHeader h{};
    bool ok = fread(&h, 1, sizeof(h), f) == sizeof(h)
        && h.magic == magic && h.version == FORMAT_VERSION
        && h.payload_size > 0 && h.payload_size <= MAX_RECIPE_BYTES;
    fclose(f);
    ImageMeta m{};
    ok = ok && load_image_meta(&m) && h.image_size == m.size;
    if (ok && magic == READ_RECIPE_MAGIC) {
        // READ recipes are format-bound once a proven RX->image map exists.
        ReadMapHeader mh{};
        std::vector<ReadMapEntry> me;
        ok = load_read_map(&mh, me);
    } else if (ok && magic == WRITE_RECIPE_MAGIC) {
        // WRITE recipes become format-bound only when the symbolic TX map
        // proved that image bytes can be substituted safely.
        WriteMapHeader wh{};
        std::vector<WriteMapPatch> wp;
        std::vector<WriteChecksumRule> wc;
        ok = load_write_map(&wh, wp, wc);
    } else {
        ok = false;
    }
    if (ok && size_out) *size_out = h.payload_size;
    if (ok && flags_out) *flags_out = h.flags;
    return ok;
}

void append_record_event(uint8_t type, const uint8_t *data, size_t len)
{
    if (record_mode.load() == RecordMode::NONE || !data || !len
            || len > UINT16_MAX || !lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (record_mode.load() == RecordMode::NONE) {
        xSemaphoreGive(lock);
        return;
    }
    const size_t need = sizeof(EventHeader) + len;
    if (record_buf.size() + need > MAX_RECIPE_BYTES) {
        record_mode = RecordMode::NONE;
        ESP_LOGE(TAG, "Recipe exceeded %u bytes; recording aborted", (unsigned)MAX_RECIPE_BYTES);
        xSemaphoreGive(lock);
        return;
    }
    const int64_t now = esp_timer_get_time();
    uint32_t delay_ms = 0;
    if (last_event_us > 0 && now > last_event_us) {
        delay_ms = static_cast<uint32_t>(
                std::min<int64_t>((now-last_event_us)/1000, 60000));
    }
    last_event_us = now;
    EventHeader h{type, static_cast<uint16_t>(len), delay_ms};
    const size_t at = record_buf.size();
    record_buf.resize(at + need);
    memcpy(record_buf.data()+at, &h, sizeof(h));
    memcpy(record_buf.data()+at+sizeof(h), data, len);
    xSemaphoreGive(lock);
}

bool receive_exact(std::vector<uint8_t> &got, size_t len, uint32_t timeout_ms)
{
    if (!replay_rx || !len) return false;
    got.resize(len);
    size_t off = 0;
    const TickType_t start = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
    while (off < len) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= timeout) return false;
        const size_t n = xStreamBufferReceive(
                replay_rx, got.data()+off, len-off, timeout-elapsed);
        if (!n) return false;
        off += n;
    }
    return true;
}

bool read_file_all(const char *path, std::vector<uint8_t> &out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return false; }
    rewind(f);
    out.resize(static_cast<size_t>(sz));
    bool ok = out.empty() || fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}


uint32_t metadata_crc_for_image(const std::vector<uint8_t> &image, uint32_t raw_size)
{
    if (raw_size > image.size()) return 0;
    if (raw_size == image.size()) return 0;
    return crc32_update(0, image.data() + raw_size, image.size() - raw_size);
}

uint32_t detect_chirp_raw_size(const std::vector<uint8_t> &image)
{
    // chirp_common.CloneModeRadio.MAGIC observed on normal CHIRP .img files.
    // Android protocol v4 supplies raw_size explicitly; this is a conservative
    // compatibility fallback for older app builds.
    static const uint8_t magic[] = {
        0x00, 0xFF, 'c','h','i','r','p', 0xEE, 'i','m','g', 0x00, 0x01
    };
    auto it = std::search(image.begin(), image.end(), magic, magic + sizeof(magic));
    return it == image.end() ? static_cast<uint32_t>(image.size())
                             : static_cast<uint32_t>(it - image.begin());
}

bool save_image_layout(uint32_t raw_size)
{
    std::vector<uint8_t> image;
    if (!read_file_all(IMAGE_BIN, image) || raw_size > image.size()) return false;
    ImageLayout layout{
        IMAGE_LAYOUT_MAGIC, MAP_FORMAT_VERSION, 0,
        static_cast<uint32_t>(image.size()), raw_size,
        metadata_crc_for_image(image, raw_size)
    };
    FILE *f = fopen(IMAGE_LAYOUT_BIN, "wb");
    if (!f) return false;
    const bool ok = fwrite(&layout, 1, sizeof(layout), f) == sizeof(layout);
    fclose(f);
    return ok;
}

bool load_image_layout(ImageLayout *layout)
{
    if (!layout) return false;
    FILE *f = fopen(IMAGE_LAYOUT_BIN, "rb");
    if (!f) return false;
    const bool ok = fread(layout, 1, sizeof(*layout), f) == sizeof(*layout);
    fclose(f);
    if (!ok || layout->magic != IMAGE_LAYOUT_MAGIC
            || layout->version != MAP_FORMAT_VERSION
            || layout->raw_size > layout->image_size) {
        return false;
    }
    std::vector<uint8_t> image;
    if (!read_file_all(IMAGE_BIN, image) || image.size() != layout->image_size) return false;
    return metadata_crc_for_image(image, layout->raw_size) == layout->metadata_crc32;
}

bool build_recorded_rx(std::vector<uint8_t> &rx)
{
    rx.clear();
    size_t off = 0;
    while (off + sizeof(EventHeader) <= record_buf.size()) {
        EventHeader eh{};
        memcpy(&eh, record_buf.data() + off, sizeof(eh));
        off += sizeof(eh);
        if (!eh.len || off + eh.len > record_buf.size()) return false;
        if (eh.type == 2) {
            rx.insert(rx.end(), record_buf.begin() + off, record_buf.begin() + off + eh.len);
        }
        off += eh.len;
    }
    return off == record_buf.size() && !rx.empty();
}

bool compile_read_map()
{
    std::vector<uint8_t> image;
    std::vector<uint8_t> taught_rx;
    if (!read_file_all(IMAGE_BIN, image) || !build_recorded_rx(taught_rx)) return false;

    ImageLayout layout{};
    if (!load_image_layout(&layout)) return false;
    if (!layout.raw_size || layout.raw_size > image.size()) return false;

    const uint8_t *raw = image.data();
    const size_t raw_size = layout.raw_size;
    std::vector<ReadMapEntry> entries;
    size_t r = 0;
    size_t c = 0;

    // Greedily locate the CHIRP raw mmap, in order, inside the taught radio RX
    // transcript. Framing/ACK/checksum bytes are skipped. Every raw byte must
    // be accounted for before the map is accepted.
    while (r < raw_size) {
        const size_t remaining = raw_size - r;
        const size_t probe = std::min<size_t>(8, remaining);
        size_t found = SIZE_MAX;

        for (size_t pos = c; pos + probe <= taught_rx.size(); ++pos) {
            if (memcmp(taught_rx.data() + pos, raw + r, probe) == 0) {
                found = pos;
                break;
            }
        }
        if (found == SIZE_MAX) {
            ESP_LOGW(TAG,
                "READ auto-map unsupported: raw image stopped matching radio RX at offset %u/%u",
                (unsigned)r, (unsigned)raw_size);
            remove(READ_MAP_BIN);
            return false;
        }

        size_t run = 0;
        while (r + run < raw_size
                && found + run < taught_rx.size()
                && raw[r + run] == taught_rx[found + run]) {
            ++run;
        }
        if (run < probe) {
            remove(READ_MAP_BIN);
            return false;
        }

        entries.push_back(ReadMapEntry{
            static_cast<uint32_t>(found),
            static_cast<uint32_t>(r),
            static_cast<uint32_t>(run)
        });
        r += run;
        c = found + run;
    }

    // Prove the compiled map against the exact taught transcript before
    // allowing a standalone image reconstruction.
    std::vector<uint8_t> verify(raw_size, 0);
    for (const auto &e : entries) {
        if ((uint64_t)e.capture_offset + e.length > taught_rx.size()
                || (uint64_t)e.image_offset + e.length > verify.size()) {
            remove(READ_MAP_BIN);
            return false;
        }
        memcpy(verify.data() + e.image_offset,
               taught_rx.data() + e.capture_offset, e.length);
    }
    if (memcmp(verify.data(), raw, raw_size) != 0) {
        ESP_LOGE(TAG, "READ auto-map self-check failed; map rejected");
        remove(READ_MAP_BIN);
        return false;
    }

    ReadMapHeader h{
        READ_MAP_MAGIC, MAP_FORMAT_VERSION,
        static_cast<uint16_t>(std::min<size_t>(entries.size(), UINT16_MAX)),
        static_cast<uint32_t>(image.size()),
        static_cast<uint32_t>(raw_size),
        static_cast<uint32_t>(taught_rx.size()),
        layout.metadata_crc32
    };
    if (entries.size() > UINT16_MAX) {
        ESP_LOGE(TAG, "READ auto-map produced too many spans");
        remove(READ_MAP_BIN);
        return false;
    }

    FILE *f = fopen(READ_MAP_BIN, "wb");
    if (!f) return false;
    bool ok = fwrite(&h, 1, sizeof(h), f) == sizeof(h);
    if (ok && !entries.empty()) {
        ok = fwrite(entries.data(), sizeof(ReadMapEntry), entries.size(), f) == entries.size();
    }
    fclose(f);
    if (!ok) {
        remove(READ_MAP_BIN);
        return false;
    }

    ESP_LOGI(TAG,
        "READ auto-map compiled: raw=%u image=%u capture=%u spans=%u metadata=%u",
        (unsigned)h.raw_size, (unsigned)h.image_size,
        (unsigned)h.taught_capture_size, (unsigned)h.entry_count,
        (unsigned)(h.image_size - h.raw_size));
    return true;
}

bool load_read_map(ReadMapHeader *h, std::vector<ReadMapEntry> &entries)
{
    if (!h) return false;
    FILE *f = fopen(READ_MAP_BIN, "rb");
    if (!f) return false;
    bool ok = fread(h, 1, sizeof(*h), f) == sizeof(*h)
        && h->magic == READ_MAP_MAGIC
        && h->version == MAP_FORMAT_VERSION
        && h->entry_count > 0
        && h->raw_size <= h->image_size;
    if (ok) {
        entries.resize(h->entry_count);
        ok = fread(entries.data(), sizeof(ReadMapEntry), entries.size(), f) == entries.size();
    }
    fclose(f);
    if (!ok) return false;

    ImageLayout layout{};
    if (!load_image_layout(&layout)) return false;
    return layout.image_size == h->image_size
        && layout.raw_size == h->raw_size
        && layout.metadata_crc32 == h->metadata_crc32;
}


uint16_t crc16_ccitt(const uint8_t *data, size_t len, uint16_t init)
{
    uint16_t crc = init;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000u) ? static_cast<uint16_t>((crc << 1) ^ 0x1021u)
                                  : static_cast<uint16_t>(crc << 1);
        }
    }
    return crc;
}

uint16_t crc16_modbus(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) ? static_cast<uint16_t>((crc >> 1) ^ 0xA001u)
                             : static_cast<uint16_t>(crc >> 1);
        }
    }
    return crc;
}

bool checksum_value(
        const std::vector<uint8_t> &packet,
        uint16_t start,
        uint16_t output,
        uint8_t algorithm,
        uint8_t width,
        uint16_t *value)
{
    if (!value || start > output || output > packet.size()) return false;
    const uint8_t *data = packet.data() + start;
    const size_t len = output - start;

    if (width == 1) {
        uint8_t v = 0;
        if (algorithm == WRITE_CSUM_SUM8 || algorithm == WRITE_CSUM_NEG_SUM8) {
            uint32_t sum = 0;
            for (size_t i = 0; i < len; ++i) sum += data[i];
            v = static_cast<uint8_t>(sum & 0xFFu);
            if (algorithm == WRITE_CSUM_NEG_SUM8) v = static_cast<uint8_t>(0u - v);
        } else if (algorithm == WRITE_CSUM_XOR8) {
            for (size_t i = 0; i < len; ++i) v ^= data[i];
        } else {
            return false;
        }
        *value = v;
        return true;
    }

    if (width == 2) {
        if (algorithm == WRITE_CSUM_CRC16_CCITT_FALSE) {
            *value = crc16_ccitt(data, len, 0xFFFFu);
            return true;
        }
        if (algorithm == WRITE_CSUM_CRC16_XMODEM) {
            *value = crc16_ccitt(data, len, 0x0000u);
            return true;
        }
        if (algorithm == WRITE_CSUM_CRC16_MODBUS) {
            *value = crc16_modbus(data, len);
            return true;
        }
    }
    return false;
}

void write_checksum(
        std::vector<uint8_t> &packet,
        const WriteChecksumRule &rule)
{
    uint16_t v = 0;
    if (!checksum_value(packet, rule.start_offset, rule.output_offset,
                        rule.algorithm, rule.width, &v)) {
        return;
    }
    if (rule.width == 1) {
        packet[rule.output_offset] = static_cast<uint8_t>(v);
    } else if (rule.width == 2) {
        if (rule.endian == 0) {
            packet[rule.output_offset] = static_cast<uint8_t>(v & 0xFFu);
            packet[rule.output_offset + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        } else {
            packet[rule.output_offset] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            packet[rule.output_offset + 1] = static_cast<uint8_t>(v & 0xFFu);
        }
    }
}

struct RawKeyEntry {
    uint64_t key;
    uint32_t offset;
    bool operator<(const RawKeyEntry &other) const {
        return key < other.key || (key == other.key && offset < other.offset);
    }
};

uint64_t load_key8(const uint8_t *p)
{
    uint64_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

struct WriteTeachEvent {
    uint32_t tx_index;
    std::vector<uint8_t> packet;
    std::vector<WriteMapPatch> patches;
};

struct ChecksumSignature {
    uint8_t algorithm;
    uint8_t width;
    uint8_t endian;
    uint8_t start_offset;
    bool operator==(const ChecksumSignature &o) const {
        return algorithm == o.algorithm && width == o.width
            && endian == o.endian && start_offset == o.start_offset;
    }
};

struct ChecksumVote {
    ChecksumSignature sig;
    uint32_t count;
};

bool patch_overlaps_output(
        const WriteMapPatch &p, uint32_t tx_index,
        uint32_t output, uint32_t width)
{
    if (p.tx_index != tx_index) return false;
    const uint64_t a0 = p.packet_offset;
    const uint64_t a1 = a0 + p.length;
    const uint64_t b0 = output;
    const uint64_t b1 = b0 + width;
    return a0 < b1 && b0 < a1;
}

bool compile_write_map()
{
    const int64_t compile_started_us = esp_timer_get_time();
    ESP_LOGI(TAG, "WRITE auto-map compile starting");

    std::vector<uint8_t> image;
    if (!read_file_all(IMAGE_BIN, image)) return false;

    ImageLayout layout{};
    if (!load_image_layout(&layout) || !layout.raw_size
            || layout.raw_size > image.size()) {
        remove(WRITE_MAP_BIN);
        return false;
    }
    const uint8_t *raw = image.data();
    const size_t raw_size = layout.raw_size;
    if (raw_size < 8) {
        remove(WRITE_MAP_BIN);
        return false;
    }

    // Build an efficient 8-byte index over the CHIRP raw mmap. This avoids
    // driver-specific knowledge and keeps teach-time matching practical even
    // for large images.
    std::vector<RawKeyEntry> index;
    index.reserve(raw_size - 7);
    for (size_t i = 0; i + 8 <= raw_size; ++i) {
        index.push_back(RawKeyEntry{load_key8(raw + i), static_cast<uint32_t>(i)});
    }
    std::sort(index.begin(), index.end());

    std::vector<WriteTeachEvent> events;
    size_t off = 0;
    uint32_t tx_index = 0;
    uint32_t raw_cursor = 0;
    while (off + sizeof(EventHeader) <= record_buf.size()) {
        EventHeader eh{};
        memcpy(&eh, record_buf.data() + off, sizeof(eh));
        off += sizeof(eh);
        if (!eh.len || off + eh.len > record_buf.size()) {
            remove(WRITE_MAP_BIN);
            return false;
        }

        if (eh.type == 1) {
            WriteTeachEvent ev{};
            ev.tx_index = tx_index++;
            ev.packet.assign(record_buf.begin() + off,
                             record_buf.begin() + off + eh.len);

            // Find the longest image span in this packet at-or-after the raw
            // cursor. Once accepted, move the cursor forward. This makes the
            // learned WRITE map monotonic and non-overlapping, which avoids
            // falsely mapping repeated 00/FF/blank-memory sequences back onto
            // the same few image offsets over and over.
            size_t packet_cursor = 0;
            while (packet_cursor + 8 <= ev.packet.size() && raw_cursor + 8 <= raw_size) {
                size_t best_packet = SIZE_MAX;
                uint32_t best_raw = 0;
                size_t best_len = 0;

                for (size_t pp = packet_cursor; pp + 8 <= ev.packet.size(); ++pp) {
                    const uint64_t key = load_key8(ev.packet.data() + pp);
                    RawKeyEntry lo{key, raw_cursor};
                    RawKeyEntry hi{key, UINT32_MAX};
                    auto first = std::lower_bound(index.begin(), index.end(), lo);
                    auto last = std::upper_bound(index.begin(), index.end(), hi);

                    // Repeated blank-memory keys can have thousands of matches.
                    // v0.2.8 inspected up to 256 candidates for every packet byte,
                    // which could keep the NimBLE host task busy long enough to
                    // starve IDLE0 and trip the task watchdog.  Monotonic mapping
                    // already gives us a strong ordering constraint, so inspect
                    // only the first few offsets at/after raw_cursor.
                    size_t candidates = 0;
                    constexpr size_t MAX_MONOTONIC_CANDIDATES = 8;
                    for (auto it = first;
                         it != last && candidates < MAX_MONOTONIC_CANDIDATES;
                         ++it, ++candidates) {
                        if (it->offset < raw_cursor) continue;
                        size_t n = 8;
                        while (pp + n < ev.packet.size()
                                && static_cast<size_t>(it->offset) + n < raw_size
                                && ev.packet[pp + n] == raw[it->offset + n]) {
                            ++n;
                        }
                        if (n > best_len
                                || (n == best_len && best_packet != SIZE_MAX
                                    && it->offset < best_raw)) {
                            best_packet = pp;
                            best_raw = it->offset;
                            best_len = n;
                        }

                        // Nothing can beat a match that consumes the rest of
                        // this packet from pp, so stop searching duplicates.
                        if (pp + n == ev.packet.size()) break;
                    }
                }

                // Require a meaningful run. 8-byte coincidences are common in
                // blank radio images; 16 bytes is still small enough for short
                // clone blocks but dramatically reduces false matches.
                if (best_packet == SIZE_MAX || best_len < 16) break;

                ev.patches.push_back(WriteMapPatch{
                    ev.tx_index, static_cast<uint32_t>(best_packet),
                    best_raw, static_cast<uint32_t>(best_len)
                });
                packet_cursor = best_packet + best_len;
                raw_cursor = best_raw + static_cast<uint32_t>(best_len);
            }
            events.push_back(std::move(ev));

            // record_commit() is called from the NimBLE GATT access callback.
            // Yield every TX event so IDLE0 and the watchdog can run while the
            // teach-time compiler works.  This does not change radio traffic:
            // the successful CHIRP write has already completed at this point.
            vTaskDelay(1);
        }
        off += eh.len;
    }
    if (off != record_buf.size() || events.empty()) {
        remove(WRITE_MAP_BIN);
        return false;
    }

    std::vector<WriteMapPatch> patches;
    std::vector<uint8_t> raw_covered(raw_size, 0);
    uint32_t mapped_events = 0;
    for (const auto &ev : events) {
        if (!ev.patches.empty()) ++mapped_events;
        for (const auto &p : ev.patches) {
            patches.push_back(p);
            for (uint32_t i = 0; i < p.length && p.image_offset + i < raw_size; ++i) {
                raw_covered[p.image_offset + i] = 1;
            }
        }
    }
    if (patches.empty()) {
        ESP_LOGW(TAG,
            "WRITE auto-map unsupported: no unchanged CHIRP raw-image spans were found in TX");
        remove(WRITE_MAP_BIN);
        return false;
    }

    // Vote for checksum signatures across image-bearing TX packets. We only
    // infer fields at the tail of a packet, and only promote signatures that
    // repeat across multiple packets. This deliberately fails closed rather
    // than guessing from a single coincidental byte.
    std::vector<ChecksumVote> votes;
    auto add_vote = [&votes](const ChecksumSignature &sig) {
        for (auto &v : votes) {
            if (v.sig == sig) { ++v.count; return; }
        }
        votes.push_back(ChecksumVote{sig, 1});
    };

    for (const auto &ev : events) {
        if (ev.patches.empty()) continue;
        const auto &pkt = ev.packet;
        if (pkt.size() >= 2) {
            const uint16_t out8 = static_cast<uint16_t>(pkt.size() - 1);
            const uint16_t max_start = std::min<uint16_t>(8, out8);
            for (uint16_t start = 0; start <= max_start; ++start) {
                for (uint8_t alg : {WRITE_CSUM_SUM8, WRITE_CSUM_NEG_SUM8, WRITE_CSUM_XOR8}) {
                    uint16_t v = 0;
                    if (checksum_value(pkt, start, out8, alg, 1, &v)
                            && pkt[out8] == static_cast<uint8_t>(v)) {
                        add_vote(ChecksumSignature{alg, 1, 0,
                                                  static_cast<uint8_t>(start)});
                    }
                }
            }
        }
        if (pkt.size() >= 3) {
            const uint16_t out16 = static_cast<uint16_t>(pkt.size() - 2);
            const uint16_t max_start = std::min<uint16_t>(8, out16);
            for (uint16_t start = 0; start <= max_start; ++start) {
                for (uint8_t alg : {WRITE_CSUM_CRC16_CCITT_FALSE,
                                    WRITE_CSUM_CRC16_XMODEM,
                                    WRITE_CSUM_CRC16_MODBUS}) {
                    uint16_t v = 0;
                    if (!checksum_value(pkt, start, out16, alg, 2, &v)) continue;
                    const uint16_t le = static_cast<uint16_t>(pkt[out16])
                                      | (static_cast<uint16_t>(pkt[out16+1]) << 8);
                    const uint16_t be = (static_cast<uint16_t>(pkt[out16]) << 8)
                                      | static_cast<uint16_t>(pkt[out16+1]);
                    if (le == v) add_vote(ChecksumSignature{
                        alg, 2, 0, static_cast<uint8_t>(start)});
                    if (be == v) add_vote(ChecksumSignature{
                        alg, 2, 1, static_cast<uint8_t>(start)});
                }
            }
        }
    }

    std::sort(votes.begin(), votes.end(),
              [](const ChecksumVote &a, const ChecksumVote &b) {
                  return a.count > b.count;
              });

    std::vector<WriteChecksumRule> checksums;
    if (!votes.empty()) {
        const uint32_t min_support = std::max<uint32_t>(
                3, (mapped_events * 3 + 3) / 4);  // >=75% of mapped TX events
        const ChecksumVote &best = votes.front();

        if (best.count >= min_support) {
            for (auto &ev : events) {
                if (ev.patches.empty()) continue;
                const uint16_t width = best.sig.width;
                if (ev.packet.size() <= width) continue;
                const uint16_t output = static_cast<uint16_t>(ev.packet.size() - width);
                uint16_t v = 0;
                if (!checksum_value(ev.packet, best.sig.start_offset, output,
                                    best.sig.algorithm, width, &v)) {
                    continue;
                }
                bool matches = false;
                if (width == 1) {
                    matches = ev.packet[output] == static_cast<uint8_t>(v);
                } else {
                    const uint16_t actual = best.sig.endian == 0
                        ? static_cast<uint16_t>(ev.packet[output])
                            | (static_cast<uint16_t>(ev.packet[output+1]) << 8)
                        : (static_cast<uint16_t>(ev.packet[output]) << 8)
                            | static_cast<uint16_t>(ev.packet[output+1]);
                    matches = actual == v;
                }
                if (!matches) continue;

                // Trim a rare accidental image-match extension into the
                // checksum field so that checksum regeneration owns it.
                for (auto &p : ev.patches) {
                    if (!patch_overlaps_output(p, ev.tx_index, output, width)) continue;
                    if (p.packet_offset < output) {
                        p.length = output - p.packet_offset;
                    } else {
                        p.length = 0;
                    }
                }
                checksums.push_back(WriteChecksumRule{
                    ev.tx_index,
                    best.sig.start_offset,
                    output,
                    best.sig.algorithm,
                    best.sig.width,
                    best.sig.endian,
                    0
                });
            }

            // Rebuild flattened patches after checksum trimming.
            patches.clear();
            std::fill(raw_covered.begin(), raw_covered.end(), 0);
            for (const auto &ev : events) {
                for (const auto &p : ev.patches) {
                    if (p.length < 8) continue;
                    patches.push_back(p);
                    for (uint32_t i = 0; i < p.length
                            && p.image_offset + i < raw_size; ++i) {
                        raw_covered[p.image_offset + i] = 1;
                    }
                }
            }
        }
    }

    uint32_t mapped_raw_bytes = 0;
    for (uint8_t c : raw_covered) mapped_raw_bytes += c ? 1u : 0u;

    bool monotonic_unique = true;
    uint64_t previous_end = 0;
    for (const auto &p : patches) {
        if (p.image_offset < previous_end) {
            monotonic_unique = false;
            break;
        }
        previous_end = static_cast<uint64_t>(p.image_offset) + p.length;
    }
    ESP_LOGI(TAG,
        "WRITE monotonic map: patches=%u uniqueRaw=%u/%u lastRawEnd=%u status=%s",
        (unsigned)patches.size(), (unsigned)mapped_raw_bytes, (unsigned)raw_size,
        (unsigned)previous_end, monotonic_unique ? "PASS" : "FAIL");

    if (!monotonic_unique) {
        ESP_LOGW(TAG, "WRITE auto-map rejected: image spans overlap or move backward");
        remove(WRITE_MAP_BIN);
        return false;
    }

    if (!mapped_raw_bytes || patches.empty()) {
        remove(WRITE_MAP_BIN);
        return false;
    }

    // Full self-check: start from each recorded packet, substitute current
    // image bytes, regenerate inferred checksums, and demand the exact original
    // taught TX byte stream. No write map is stored unless this proof passes.
    for (const auto &ev : events) {
        std::vector<uint8_t> rebuilt = ev.packet;
        for (const auto &p : patches) {
            if (p.tx_index != ev.tx_index) continue;
            if ((uint64_t)p.packet_offset + p.length > rebuilt.size()
                    || (uint64_t)p.image_offset + p.length > raw_size) {
                remove(WRITE_MAP_BIN);
                return false;
            }
            memcpy(rebuilt.data() + p.packet_offset,
                   raw + p.image_offset, p.length);
        }
        for (const auto &c : checksums) {
            if (c.tx_index != ev.tx_index) continue;
            if ((uint32_t)c.output_offset + c.width > rebuilt.size()) {
                remove(WRITE_MAP_BIN);
                return false;
            }
            write_checksum(rebuilt, c);
        }
        if (rebuilt != ev.packet) {
            ESP_LOGE(TAG, "WRITE auto-map self-check failed at TX event %u",
                     (unsigned)ev.tx_index);
            remove(WRITE_MAP_BIN);
            return false;
        }
    }

    // Safety gate: accept a dynamic write map only when the successful
    // CHIRP upload is predominantly explained by raw-image substitutions plus
    // recognized checksum bytes. Sparse coincidental matches inside an encoded
    // or transformed payload must not enable GPIO5.
    uint64_t mapped_packet_bytes = 0;
    uint64_t candidate_packet_bytes = 0;
    uint32_t image_bearing_events = 0;
    uint32_t checksum_bearing_events = 0;
    uint32_t weak_events = 0;

    for (const auto &ev : events) {
        if (ev.patches.empty()) continue;
        ++image_bearing_events;

        uint32_t mapped_here = 0;
        for (const auto &p : patches) {
            if (p.tx_index == ev.tx_index) mapped_here += p.length;
        }

        uint32_t checksum_width = 0;
        for (const auto &c : checksums) {
            if (c.tx_index == ev.tx_index) checksum_width += c.width;
        }
        if (checksum_width) ++checksum_bearing_events;

        const uint32_t packet_bytes = static_cast<uint32_t>(ev.packet.size());
        const uint32_t candidate_here =
            packet_bytes > checksum_width ? packet_bytes - checksum_width : packet_bytes;

        mapped_packet_bytes += mapped_here;
        candidate_packet_bytes += candidate_here;

        // Less than 25% explained in an individual image-bearing packet is
        // suspicious. Permit at most 10% such packets overall.
        if (candidate_here && (uint64_t)mapped_here * 4u < candidate_here) {
            ++weak_events;
        }
    }

    const uint32_t coverage_permille = candidate_packet_bytes
        ? static_cast<uint32_t>((mapped_packet_bytes * 1000u) / candidate_packet_bytes)
        : 0;

    const uint32_t unique_ratio_permille = mapped_packet_bytes
        ? static_cast<uint32_t>((static_cast<uint64_t>(mapped_raw_bytes) * 1000u)
                                / mapped_packet_bytes)
        : 0;

    const bool coverage_ok =
        image_bearing_events > 0
        && coverage_permille >= 600
        && weak_events * 10u <= image_bearing_events
        // A valid monotonic clone upload should not repeatedly source the same
        // small raw region. Require >=90% unique raw bytes relative to mapped
        // packet bytes. Sparse uploads still pass because both values shrink
        // together.
        && unique_ratio_permille >= 900;

    const bool checksum_coverage_ok =
        checksums.empty()
        || (checksum_bearing_events * 4u >= image_bearing_events * 3u);

    ESP_LOGI(TAG,
        "WRITE coverage validation: imageEvents=%u mappedPacketBytes=%u "
        "candidatePacketBytes=%u coverage=%u.%u%% uniqueRatio=%u.%u%% "
        "weakEvents=%u checksumEvents=%u",
        (unsigned)image_bearing_events,
        (unsigned)mapped_packet_bytes,
        (unsigned)candidate_packet_bytes,
        (unsigned)(coverage_permille / 10u),
        (unsigned)(coverage_permille % 10u),
        (unsigned)(unique_ratio_permille / 10u),
        (unsigned)(unique_ratio_permille % 10u),
        (unsigned)weak_events,
        (unsigned)checksum_bearing_events);

    if (!coverage_ok || !checksum_coverage_ok) {
        ESP_LOGW(TAG,
            "WRITE auto-map rejected by safety gate: payload is not sufficiently "
            "explained by the CHIRP raw-image/checksum model. "
            "Likely transformed, encoded, or incompletely mapped write protocol.");
        remove(WRITE_MAP_BIN);
        return false;
    }

    WriteMapHeader h{
        WRITE_MAP_MAGIC, MAP_FORMAT_VERSION, 0,
        static_cast<uint32_t>(patches.size()),
        static_cast<uint32_t>(checksums.size()),
        static_cast<uint32_t>(image.size()),
        static_cast<uint32_t>(raw_size),
        layout.metadata_crc32,
        tx_index,
        mapped_raw_bytes
    };

    FILE *f = fopen(WRITE_MAP_BIN, "wb");
    if (!f) return false;
    bool ok = fwrite(&h, 1, sizeof(h), f) == sizeof(h);
    if (ok && !patches.empty()) {
        ok = fwrite(patches.data(), sizeof(WriteMapPatch), patches.size(), f)
                == patches.size();
    }
    if (ok && !checksums.empty()) {
        ok = fwrite(checksums.data(), sizeof(WriteChecksumRule), checksums.size(), f)
                == checksums.size();
    }
    fclose(f);
    if (!ok) {
        remove(WRITE_MAP_BIN);
        return false;
    }

    const uint32_t compile_ms = static_cast<uint32_t>(
        (esp_timer_get_time() - compile_started_us) / 1000);
    ESP_LOGI(TAG,
        "WRITE auto-map compiled: raw=%u image=%u txEvents=%u patches=%u "
        "checksums=%u mappedRaw=%u/%u metadata=%u compileMs=%u",
        (unsigned)h.raw_size, (unsigned)h.image_size,
        (unsigned)h.taught_tx_events, (unsigned)h.patch_count,
        (unsigned)h.checksum_count, (unsigned)h.mapped_raw_bytes,
        (unsigned)h.raw_size, (unsigned)(h.image_size - h.raw_size),
        (unsigned)compile_ms);

    if (h.checksum_count == 0) {
        ESP_LOGW(TAG,
            "WRITE auto-map found no repeated supported tail checksum; "
            "only literal framing plus mapped image bytes will be replayed");
    }
    return true;
}

bool load_write_map(
        WriteMapHeader *h,
        std::vector<WriteMapPatch> &patches,
        std::vector<WriteChecksumRule> &checksums)
{
    if (!h) return false;
    FILE *f = fopen(WRITE_MAP_BIN, "rb");
    if (!f) return false;
    bool ok = fread(h, 1, sizeof(*h), f) == sizeof(*h)
        && h->magic == WRITE_MAP_MAGIC
        && h->version == MAP_FORMAT_VERSION
        && h->patch_count > 0
        && h->raw_size <= h->image_size
        && h->patch_count < 100000
        && h->checksum_count < 100000;
    if (ok) {
        patches.resize(h->patch_count);
        ok = fread(patches.data(), sizeof(WriteMapPatch), patches.size(), f)
                == patches.size();
    }
    if (ok && h->checksum_count) {
        checksums.resize(h->checksum_count);
        ok = fread(checksums.data(), sizeof(WriteChecksumRule), checksums.size(), f)
                == checksums.size();
    }
    fclose(f);
    if (!ok) return false;

    ImageLayout layout{};
    if (!load_image_layout(&layout)) return false;
    return layout.image_size == h->image_size
        && layout.raw_size == h->raw_size
        && layout.metadata_crc32 == h->metadata_crc32;
}

bool reconstruct_image_from_capture(const char *capture_path)
{
    ReadMapHeader mh{};
    std::vector<ReadMapEntry> entries;
    if (!load_read_map(&mh, entries)) return false;

    std::vector<uint8_t> capture;
    std::vector<uint8_t> image;
    if (!read_file_all(capture_path, capture)
            || !read_file_all(IMAGE_BIN, image)
            || capture.size() != mh.taught_capture_size
            || image.size() != mh.image_size) {
        return false;
    }

    for (const auto &e : entries) {
        if ((uint64_t)e.capture_offset + e.length > capture.size()
                || (uint64_t)e.image_offset + e.length > mh.raw_size) {
            return false;
        }
        memcpy(image.data() + e.image_offset,
               capture.data() + e.capture_offset, e.length);
    }

    // Metadata tail is deliberately preserved from the CHIRP-produced image.
    if (metadata_crc_for_image(image, mh.raw_size) != mh.metadata_crc32) {
        ESP_LOGE(TAG, "READ reconstruction metadata guard failed");
        return false;
    }

    const char *fresh_tmp = "/spiffs/image.fresh.tmp";
    FILE *f = fopen(fresh_tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(image.data(), 1, image.size(), f) == image.size();
    fclose(f);
    if (!ok) {
        remove(fresh_tmp);
        return false;
    }

    const uint32_t fresh_crc = crc32_update(0, image.data(), image.size());
    remove(IMAGE_BIN);
    if (rename(fresh_tmp, IMAGE_BIN) != 0) return false;

    ImageMeta meta{IMAGE_MAGIC, FORMAT_VERSION, 0,
                   static_cast<uint32_t>(image.size()), fresh_crc};
    FILE *mf = fopen(IMAGE_META, "wb");
    if (!mf) return false;
    ok = fwrite(&meta, 1, sizeof(meta), mf) == sizeof(meta);
    fclose(mf);
    if (!ok) return false;

    ESP_LOGW(TAG,
        "Standalone READ reconstructed fresh CHIRP image: %u bytes raw=%u metadata=%u crc=%08lx spans=%u",
        (unsigned)image.size(), (unsigned)mh.raw_size,
        (unsigned)(mh.image_size - mh.raw_size),
        (unsigned long)fresh_crc, (unsigned)mh.entry_count);
    return true;
}

bool recorded_read_rx_equals_image()
{
    ImageMeta meta{};
    if (!load_image_meta(&meta)) return false;
    std::vector<uint8_t> image;
    if (!read_file_all(IMAGE_BIN, image) || image.size() != meta.size) return false;

    std::vector<uint8_t> rx;
    size_t off = 0;
    while (off + sizeof(EventHeader) <= record_buf.size()) {
        EventHeader eh{};
        memcpy(&eh, record_buf.data()+off, sizeof(eh));
        off += sizeof(eh);
        if (!eh.len || off + eh.len > record_buf.size()) return false;
        if (eh.type == 2) {
            rx.insert(rx.end(), record_buf.begin()+off, record_buf.begin()+off+eh.len);
        }
        off += eh.len;
    }
    return rx == image;
}

esp_err_t record_begin(RecordMode mode)
{
    if (mode == RecordMode::NONE
            || record_mode.load() != RecordMode::NONE
            || replay_mode.load() != ReplayMode::NONE) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    record_buf.clear();
    record_buf.reserve(64*1024);
    last_event_us = esp_timer_get_time();
    record_mode = mode;
    xSemaphoreGive(lock);
    ESP_LOGI(TAG, "Recording verified PocketCHIRP %s recipe",
             mode == RecordMode::READ ? "read" : "write");
    return ESP_OK;
}

esp_err_t record_commit(RecordMode expected, const char *path, uint32_t magic)
{
    if (record_mode.exchange(RecordMode::NONE) != expected) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(lock, portMAX_DELAY);

    ImageMeta image{};
    if (!load_image_meta(&image)) {
        record_buf.clear();
        xSemaphoreGive(lock);
        ESP_LOGE(TAG, "Cannot commit recipe without a valid staged image");
        return ESP_ERR_INVALID_STATE;
    }

    uint16_t flags = 0;
    if (expected == RecordMode::READ && recorded_read_rx_equals_image()) {
        flags |= RECIPE_FLAG_DIRECT_IMAGE_RX;
    }

    bool read_map_ok = true;
    bool write_map_ok = true;
    if (expected == RecordMode::READ) {
        read_map_ok = compile_read_map();
    } else if (expected == RecordMode::WRITE) {
        write_map_ok = compile_write_map();
    }

    FILE *f = fopen(path, "wb");
    if (!f) {
        record_buf.clear();
        xSemaphoreGive(lock);
        return ESP_FAIL;
    }
    RecipeHeader h{
        magic, FORMAT_VERSION, flags,
        static_cast<uint32_t>(record_buf.size()), image.size, image.crc32
    };
    bool ok = fwrite(&h,1,sizeof(h),f)==sizeof(h);
    if (ok && !record_buf.empty()) {
        ok = fwrite(record_buf.data(),1,record_buf.size(),f)==record_buf.size();
    }
    fclose(f);
    const size_t n = record_buf.size();
    record_buf.clear();
    xSemaphoreGive(lock);

    if (!ok || !n) {
        remove(path);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Committed verified %s recipe: %u bytes%s",
             expected == RecordMode::READ ? "read" : "write",
             (unsigned)n,
             flags & RECIPE_FLAG_DIRECT_IMAGE_RX ? " (direct image stream)" : "");
    if (expected == RecordMode::READ && !read_map_ok) {
        ESP_LOGW(TAG,
            "READ recipe replay is available, but automatic CHIRP image reconstruction "
            "is unsupported for this transformed/encrypted driver");
    }
    if (expected == RecordMode::WRITE && !write_map_ok) {
        ESP_LOGW(TAG,
            "WRITE recipe recorded, but dynamic image substitution is unsupported; "
            "GPIO5 is disabled for safety");
        remove(WRITE_RECIPE_BIN);
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

void record_abort(RecordMode expected)
{
    RecordMode current = record_mode.load();
    if (current != expected && current != RecordMode::NONE) return;
    record_mode = RecordMode::NONE;
    if (lock) {
        xSemaphoreTake(lock, portMAX_DELAY);
        record_buf.clear();
        xSemaphoreGive(lock);
    }
}

bool apply_event_line(uint8_t type, const std::vector<uint8_t> &payload)
{
    if (type == 3) {
        if (payload.size() != 7) return false;
        uint32_t baud = (uint32_t)payload[0]
                | ((uint32_t)payload[1] << 8)
                | ((uint32_t)payload[2] << 16)
                | ((uint32_t)payload[3] << 24);
        return usb_bridge_set_line(baud, payload[4], payload[5], payload[6]) == ESP_OK;
    }
    if (type == 4) {
        if (payload.size() != 2) return false;
        return usb_bridge_set_lines(payload[0] != 0, payload[1] != 0) == ESP_OK;
    }
    return false;
}

void write_replay_task(void *)
{
    esp_err_t final_status = ESP_FAIL;
    do {
        if (!usb_bridge_connected()) {
            ESP_LOGE(TAG, "Standalone WRITE: no USB programming cable/radio path detected");
            break;
        }
        ImageMeta meta{};
        if (!load_image_meta(&meta)) {
            ESP_LOGE(TAG, "Standalone WRITE: no valid stored image");
            break;
        }
        FILE *f = fopen(WRITE_RECIPE_BIN, "rb");
        if (!f) {
            ESP_LOGE(TAG, "Standalone WRITE: no verified write recipe");
            break;
        }
        RecipeHeader rh{};
        if (fread(&rh, 1, sizeof(rh), f) != sizeof(rh)
                || rh.magic != WRITE_RECIPE_MAGIC
                || rh.version != FORMAT_VERSION
                || rh.image_size != meta.size) {
            fclose(f);
            ESP_LOGE(TAG, "Standalone WRITE: invalid recipe header");
            break;
        }

        WriteMapHeader wh{};
        std::vector<WriteMapPatch> patches;
        std::vector<WriteChecksumRule> checksums;
        std::vector<uint8_t> image;
        if (!load_write_map(&wh, patches, checksums)
                || !read_file_all(IMAGE_BIN, image)
                || image.size() != wh.image_size) {
            fclose(f);
            ESP_LOGE(TAG, "Standalone WRITE: no valid dynamic write map");
            break;
        }

        xStreamBufferReset(replay_rx);
        usb_bridge_set_session(false);
        ESP_LOGW(TAG,
            "Standalone WRITE starting: image=%u bytes crc=%08lx recipe=%u bytes "
            "patches=%u checksums=%u",
            (unsigned)meta.size, (unsigned long)meta.crc32,
            (unsigned)rh.payload_size, (unsigned)wh.patch_count,
            (unsigned)wh.checksum_count);

        uint32_t consumed = 0;
        uint32_t tx_index = 0;
        bool ok = true;
        while (consumed < rh.payload_size) {
            EventHeader eh{};
            if (fread(&eh, 1, sizeof(eh), f) != sizeof(eh)) { ok=false; break; }
            consumed += sizeof(eh);
            if (!eh.len || consumed + eh.len > rh.payload_size) { ok=false; break; }
            std::vector<uint8_t> payload(eh.len);
            if (fread(payload.data(), 1, eh.len, f) != eh.len) { ok=false; break; }
            consumed += eh.len;
            if (eh.delay_ms) {
                vTaskDelay(pdMS_TO_TICKS(std::min<uint32_t>(eh.delay_ms, 5000)));
            }

            if (eh.type == 1) {
                // Turn the taught literal packet into a packet for the current
                // stored image by applying only the map that was proven during
                // the successful PocketCHIRP write.
                for (const auto &p : patches) {
                    if (p.tx_index != tx_index) continue;
                    if ((uint64_t)p.packet_offset + p.length > payload.size()
                            || (uint64_t)p.image_offset + p.length > wh.raw_size) {
                        ESP_LOGE(TAG, "Standalone WRITE aborted: map bounds failure");
                        ok=false; break;
                    }
                    memcpy(payload.data() + p.packet_offset,
                           image.data() + p.image_offset, p.length);
                }
                if (!ok) break;
                for (const auto &c : checksums) {
                    if (c.tx_index != tx_index) continue;
                    if ((uint32_t)c.output_offset + c.width > payload.size()) {
                        ESP_LOGE(TAG, "Standalone WRITE aborted: checksum map bounds failure");
                        ok=false; break;
                    }
                    write_checksum(payload, c);
                }
                if (!ok) break;

                if (usb_bridge_write_blocking(payload.data(), payload.size(), 3000) != ESP_OK) {
                    ESP_LOGE(TAG, "Standalone WRITE aborted: USB transmit failed");
                    ok=false; break;
                }
                ++tx_index;
            } else if (eh.type == 2) {
                std::vector<uint8_t> got;
                if (!receive_exact(got, payload.size(), REPLAY_RX_TIMEOUT_MS)
                        || got != payload) {
                    ESP_LOGE(TAG, "Standalone WRITE aborted: radio response mismatch/timeout");
                    ok=false; break;
                }
            } else if (eh.type == 3 || eh.type == 4) {
                if (!apply_event_line(eh.type, payload)) {
                    ESP_LOGE(TAG, "Standalone WRITE aborted: serial line setup failed");
                    ok=false; break;
                }
            } else {
                ok=false; break;
            }
        }
        fclose(f);
        if (!ok) break;
        final_status = ESP_OK;
        ESP_LOGW(TAG, "Standalone WRITE completed using current stored image; all recorded radio responses matched");
    } while (false);

    if (final_status != ESP_OK) {
        ESP_LOGE(TAG, "Standalone WRITE FAILED; no further recipe data was sent");
    }
    replay_mode = ReplayMode::NONE;
    vTaskDelete(nullptr);
}

void read_replay_task(void *)
{
    esp_err_t final_status = ESP_FAIL;
    bool direct_image = false;
    do {
        if (!usb_bridge_connected()) {
            ESP_LOGE(TAG, "Standalone READ: no USB programming cable/radio path detected");
            break;
        }
        ImageMeta meta{};
        if (!load_image_meta(&meta)) {
            ESP_LOGE(TAG, "Standalone READ: no staged image/template");
            break;
        }
        FILE *f = fopen(READ_RECIPE_BIN, "rb");
        if (!f) {
            ESP_LOGE(TAG, "Standalone READ: no verified read recipe");
            break;
        }
        RecipeHeader rh{};
        if (fread(&rh, 1, sizeof(rh), f) != sizeof(rh)
                || rh.magic != READ_RECIPE_MAGIC
                || rh.version != FORMAT_VERSION
                || rh.image_size != meta.size) {
            fclose(f);
            ESP_LOGE(TAG, "Standalone READ: invalid recipe header");
            break;
        }
        direct_image = (rh.flags & RECIPE_FLAG_DIRECT_IMAGE_RX) != 0;

        FILE *capture = fopen(READ_CAPTURE_TMP, "wb");
        if (!capture) {
            fclose(f);
            ESP_LOGE(TAG, "Standalone READ: cannot create capture file");
            break;
        }

        xStreamBufferReset(replay_rx);
        usb_bridge_set_session(false);
        ESP_LOGW(TAG, "Standalone READ starting: recipe=%u bytes directImage=%s",
                 (unsigned)rh.payload_size, direct_image ? "YES" : "NO");

        uint32_t consumed = 0;
        uint32_t captured = 0;
        bool ok = true;
        while (consumed < rh.payload_size) {
            EventHeader eh{};
            if (fread(&eh, 1, sizeof(eh), f) != sizeof(eh)) { ok=false; break; }
            consumed += sizeof(eh);
            if (!eh.len || consumed + eh.len > rh.payload_size) { ok=false; break; }
            std::vector<uint8_t> payload(eh.len);
            if (fread(payload.data(), 1, eh.len, f) != eh.len) { ok=false; break; }
            consumed += eh.len;
            if (eh.delay_ms) {
                vTaskDelay(pdMS_TO_TICKS(std::min<uint32_t>(eh.delay_ms, 5000)));
            }

            if (eh.type == 1) {
                if (usb_bridge_write_blocking(payload.data(), payload.size(), 3000) != ESP_OK) {
                    ESP_LOGE(TAG, "Standalone READ aborted: USB transmit failed");
                    ok=false; break;
                }
            } else if (eh.type == 2) {
                std::vector<uint8_t> got;
                if (!receive_exact(got, payload.size(), REPLAY_RX_TIMEOUT_MS)) {
                    ESP_LOGE(TAG, "Standalone READ aborted: response timeout");
                    ok=false; break;
                }
                if (!got.empty() && fwrite(got.data(), 1, got.size(), capture) != got.size()) {
                    ESP_LOGE(TAG, "Standalone READ aborted: capture write failed");
                    ok=false; break;
                }
                captured += static_cast<uint32_t>(got.size());
            } else if (eh.type == 3 || eh.type == 4) {
                if (!apply_event_line(eh.type, payload)) {
                    ESP_LOGE(TAG, "Standalone READ aborted: serial line setup failed");
                    ok=false; break;
                }
            } else {
                ok=false; break;
            }
        }
        fclose(f);
        fflush(capture);
        fclose(capture);

        if (!ok) {
            remove(READ_CAPTURE_TMP);
            break;
        }

        remove(READ_CAPTURE_BIN);
        if (rename(READ_CAPTURE_TMP, READ_CAPTURE_BIN) != 0) {
            ESP_LOGE(TAG, "Standalone READ: could not commit capture");
            break;
        }

        if (reconstruct_image_from_capture(READ_CAPTURE_BIN)) {
            ESP_LOGW(TAG,
                "Standalone READ completed: capture=%u bytes and fresh CHIRP image is ready",
                (unsigned)captured);
        } else if (direct_image) {
            uint32_t cap_size=0;
            const uint32_t cap_crc = file_crc32(READ_CAPTURE_BIN, &cap_size);
            if (cap_size != meta.size) {
                ESP_LOGE(TAG, "Standalone READ direct-image size mismatch: got=%u expected=%u",
                         (unsigned)cap_size, (unsigned)meta.size);
                break;
            }
            remove(IMAGE_BIN);
            if (rename(READ_CAPTURE_BIN, IMAGE_BIN) != 0) {
                ESP_LOGE(TAG, "Standalone READ: could not replace stored image");
                break;
            }
            ImageMeta fresh{IMAGE_MAGIC, FORMAT_VERSION, 0, cap_size, cap_crc};
            FILE *mf=fopen(IMAGE_META, "wb");
            if (!mf || fwrite(&fresh,1,sizeof(fresh),mf)!=sizeof(fresh)) {
                if (mf) fclose(mf);
                ESP_LOGE(TAG, "Standalone READ: could not update image metadata");
                break;
            }
            fclose(mf);
            ESP_LOGW(TAG, "Standalone READ completed: stored image refreshed (%u bytes crc=%08lx)",
                     (unsigned)cap_size, (unsigned long)cap_crc);
        } else {
            ESP_LOGW(TAG,
                "Standalone READ completed: captured %u radio-response bytes, but this driver "
                "does not expose its complete raw mmap unchanged on the wire. Stored image unchanged.",
                (unsigned)captured);
        }
        final_status = ESP_OK;
    } while (false);

    if (final_status != ESP_OK) {
        ESP_LOGE(TAG, "Standalone READ FAILED; stored image was left unchanged");
    }
    replay_mode = ReplayMode::NONE;
    vTaskDelete(nullptr);
}

void button_task(void *)
{
    // Safety model for maintained slide switches:
    //  * A control is NEVER armed merely because it is LOW at boot.
    //  * USB attach/detach disarms both controls.
    //  * A control must be observed released (HIGH) continuously before it can arm.
    //  * An operation starts only after a fresh HIGH->LOW transition remains LOW
    //    through the debounce interval.
    //  * After firing, that control stays disarmed until it is released HIGH again.
    //
    // This prevents USB insertion, boot-time pin state, or a held switch from being
    // interpreted as a READ/WRITE command.
    constexpr int64_t RELEASE_ARM_US = 500000;   // 500 ms stable HIGH to arm
    constexpr int64_t PRESS_DEBOUNCE_US = 150000; // 150 ms stable LOW to fire

    bool read_armed = false;
    bool write_armed = false;
    bool read_pending = false;
    bool write_pending = false;
    int64_t read_high_since = 0;
    int64_t write_high_since = 0;
    int64_t read_low_since = 0;
    int64_t write_low_since = 0;
    bool usb_prev = usb_bridge_connected();
    bool both_low_reported = false;

    ESP_LOGI(TAG,
        "GPIO controls safety-locked at startup; release GPIO%d/GPIO%d HIGH for 500 ms to arm",
        FP_STORE_GPIO, FP_WRITE_GPIO);

    while (true) {
        const int64_t now = esp_timer_get_time();
        const bool usb_now = usb_bridge_connected();
        const bool read_low = gpio_get_level((gpio_num_t)FP_STORE_GPIO) == 0;
        const bool write_low = gpio_get_level((gpio_num_t)FP_WRITE_GPIO) == 0;

        // USB hot-plug is not a control event. Force a fresh released state after
        // every attach/detach before either slide switch can command an operation.
        if (usb_now != usb_prev) {
            ESP_LOGI(TAG,
                "USB %s: READ/WRITE controls disarmed until both switches are released",
                usb_now ? "attached" : "detached");
            read_armed = false;
            write_armed = false;
            read_pending = false;
            write_pending = false;
            read_high_since = write_high_since = 0;
            read_low_since = write_low_since = 0;
            both_low_reported = false;
            usb_prev = usb_now;
        }

        // Fail closed if both active-low inputs are asserted at once. This is a
        // wiring/noise condition, never a valid READ+WRITE request.
        if (read_low && write_low) {
            if (!both_low_reported) {
                ESP_LOGW(TAG,
                    "GPIO%d and GPIO%d are LOW together; controls locked out until released",
                    FP_STORE_GPIO, FP_WRITE_GPIO);
                both_low_reported = true;
            }
            read_armed = false;
            write_armed = false;
            read_pending = false;
            write_pending = false;
            read_high_since = write_high_since = 0;
            read_low_since = write_low_since = 0;
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }
        both_low_reported = false;

        // READ/STORE arm/release logic.
        if (!read_low) {
            read_pending = false;
            read_low_since = 0;
            if (!read_armed) {
                if (!read_high_since) read_high_since = now;
                if (now - read_high_since >= RELEASE_ARM_US) {
                    read_armed = true;
                    ESP_LOGI(TAG, "GPIO%d READ/STORE armed", FP_STORE_GPIO);
                }
            }
        } else {
            read_high_since = 0;
            if (read_armed) {
                if (!read_pending) {
                    read_pending = true;
                    read_low_since = now;
                } else if (now - read_low_since >= PRESS_DEBOUNCE_US) {
                    // Consume the arm before starting anything. A maintained LOW
                    // cannot fire again until the switch is released and re-armed.
                    read_armed = false;
                    read_pending = false;
                    read_low_since = 0;

                    field_programmer_info_t info{};
                    field_programmer_get_info(&info);
                    if (info.read_recipe_valid && usb_bridge_connected()) {
                        const esp_err_t err = field_programmer_read_stored_async();
                        if (err != ESP_OK) {
                            ESP_LOGE(TAG, "GPIO%d READ rejected: %s",
                                     FP_STORE_GPIO, esp_err_to_name(err));
                        }
                    } else {
                        ESP_LOGW(TAG,
                            "GPIO%d READ/STATUS: image=%s (%u bytes) readRecipe=%s writeRecipe=%s",
                            FP_STORE_GPIO,
                            info.image_valid?"READY":"NONE", (unsigned)info.image_size,
                            info.read_recipe_valid?"READY":"NONE",
                            info.write_recipe_valid?"READY":"NONE");
                    }
                }
            }
        }

        // WRITE arm/release logic.
        if (!write_low) {
            write_pending = false;
            write_low_since = 0;
            if (!write_armed) {
                if (!write_high_since) write_high_since = now;
                if (now - write_high_since >= RELEASE_ARM_US) {
                    write_armed = true;
                    ESP_LOGI(TAG, "GPIO%d WRITE armed", FP_WRITE_GPIO);
                }
            }
        } else {
            write_high_since = 0;
            if (write_armed) {
                if (!write_pending) {
                    write_pending = true;
                    write_low_since = now;
                } else if (now - write_low_since >= PRESS_DEBOUNCE_US) {
                    // Same one-shot safety rule as READ/STORE.
                    write_armed = false;
                    write_pending = false;
                    write_low_since = 0;

                    const esp_err_t err = field_programmer_write_stored_async();
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "GPIO%d WRITE rejected: %s",
                                 FP_WRITE_GPIO, esp_err_to_name(err));
                    }
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(25));
    }
}
} // namespace

void field_programmer_init(void)
{
    lock = xSemaphoreCreateMutex();
    replay_rx = xStreamBufferCreate(8192, 1);
    if (!lock || !replay_rx) abort();

    esp_vfs_spiffs_conf_t conf{};
    conf.base_path = "/spiffs";
    conf.partition_label = "storage";
    conf.max_files = 8;
    conf.format_if_mount_failed = true;
    ESP_ERROR_CHECK(esp_vfs_spiffs_register(&conf));

    gpio_config_t io{};
    io.pin_bit_mask = (1ULL<<FP_STORE_GPIO) | (1ULL<<FP_WRITE_GPIO);
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&io));

    xTaskCreate(button_task, "fp_buttons", 4096, nullptr, 5, nullptr);
    ESP_LOGI(TAG,
        "Field Programmer storage/buttons ready: GPIO%d READ/STORE, GPIO%d WRITE",
        FP_STORE_GPIO, FP_WRITE_GPIO);
}

void field_programmer_get_info(field_programmer_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    ImageMeta m{};
    if (load_image_meta(&m)) {
        uint32_t actual_size=0;
        const uint32_t actual_crc=file_crc32(IMAGE_BIN, &actual_size);
        if (actual_size == m.size && actual_crc == m.crc32) {
            out->image_valid=true;
            out->image_size=m.size;
            out->image_crc32=m.crc32;
        }
    }
    out->write_recipe_valid = recipe_valid(
            WRITE_RECIPE_BIN, WRITE_RECIPE_MAGIC, &out->write_recipe_size);
    out->read_recipe_valid = recipe_valid(
            READ_RECIPE_BIN, READ_RECIPE_MAGIC, &out->read_recipe_size);
    out->write_replay_active = replay_mode.load() == ReplayMode::WRITE;
    out->read_replay_active = replay_mode.load() == ReplayMode::READ;
}

esp_err_t field_programmer_image_begin(
        uint32_t expected_size, uint32_t expected_crc32, uint32_t raw_size)
{
    if (!expected_size || expected_size > 0x1C0000u) return ESP_ERR_INVALID_SIZE;
    if (staged_file) { fclose(staged_file); staged_file=nullptr; }
    remove(IMAGE_TMP);
    staged_file=fopen(IMAGE_TMP, "wb");
    if (!staged_file) return ESP_FAIL;
    staged_size=expected_size;
    staged_crc=expected_crc32;
    staged_raw_size=raw_size;
    staged_written=0;
    return ESP_OK;
}

esp_err_t field_programmer_image_write(uint32_t offset, const uint8_t *data, size_t len)
{
    if (!staged_file || !data || !len) return ESP_ERR_INVALID_STATE;
    if (offset != staged_written || staged_written + len > staged_size) {
        return ESP_ERR_INVALID_ARG;
    }
    if (fwrite(data, 1, len, staged_file) != len) return ESP_FAIL;
    staged_written += static_cast<uint32_t>(len);
    return ESP_OK;
}

esp_err_t field_programmer_image_commit(void)
{
    if (!staged_file) return ESP_ERR_INVALID_STATE;
    fflush(staged_file);
    fclose(staged_file);
    staged_file=nullptr;
    uint32_t actual_size=0;
    const uint32_t actual_crc=file_crc32(IMAGE_TMP, &actual_size);
    if (actual_size != staged_size || actual_crc != staged_crc) {
        remove(IMAGE_TMP);
        return ESP_ERR_INVALID_CRC;
    }
    remove(IMAGE_BIN);
    if (rename(IMAGE_TMP, IMAGE_BIN) != 0) return ESP_FAIL;
    ImageMeta m{IMAGE_MAGIC, FORMAT_VERSION, 0, actual_size, actual_crc};
    FILE *mf=fopen(IMAGE_META, "wb");
    if (!mf) return ESP_FAIL;
    const bool ok=fwrite(&m,1,sizeof(m),mf)==sizeof(m);
    fclose(mf);
    if (ok) {
        std::vector<uint8_t> image;
        uint32_t raw_size = staged_raw_size;
        if (read_file_all(IMAGE_BIN, image)) {
            if (!raw_size || raw_size > image.size()) {
                raw_size = detect_chirp_raw_size(image);
            }
            if (!save_image_layout(raw_size)) {
                ESP_LOGW(TAG, "Stored image, but could not persist raw/metadata layout");
            } else {
                ESP_LOGI(TAG, "Image layout: raw=%u metadata=%u",
                         (unsigned)raw_size, (unsigned)(actual_size - raw_size));
            }
        }
    }
    ESP_LOGI(TAG, "Stored radio image: %u bytes crc=%08lx",
             (unsigned)actual_size, (unsigned long)actual_crc);
    return ok?ESP_OK:ESP_FAIL;
}

esp_err_t field_programmer_erase_image(void)
{
    if (staged_file) { fclose(staged_file); staged_file=nullptr; }
    remove(IMAGE_TMP);
    remove(IMAGE_BIN);
    remove(IMAGE_META);
    remove(WRITE_RECIPE_BIN);
    remove(READ_RECIPE_BIN);
    remove(READ_CAPTURE_TMP);
    remove(READ_CAPTURE_BIN);
    remove(IMAGE_LAYOUT_BIN);
    remove(READ_MAP_BIN);
    remove(WRITE_MAP_BIN);
    return ESP_OK;
}

esp_err_t field_programmer_record_write_begin(void)
{
    return record_begin(RecordMode::WRITE);
}

esp_err_t field_programmer_record_write_commit(void)
{
    return record_commit(RecordMode::WRITE, WRITE_RECIPE_BIN, WRITE_RECIPE_MAGIC);
}

void field_programmer_record_write_abort(void)
{
    record_abort(RecordMode::WRITE);
}

esp_err_t field_programmer_record_read_begin(void)
{
    return record_begin(RecordMode::READ);
}

esp_err_t field_programmer_record_read_commit(void)
{
    return record_commit(RecordMode::READ, READ_RECIPE_BIN, READ_RECIPE_MAGIC);
}

void field_programmer_record_read_abort(void)
{
    record_abort(RecordMode::READ);
}

void field_programmer_note_host_tx(const uint8_t *data, size_t len)
{
    append_record_event(1, data, len);
}

void field_programmer_note_radio_rx(const uint8_t *data, size_t len)
{
    append_record_event(2, data, len);
    if (replay_mode.load() != ReplayMode::NONE && replay_rx && data && len) {
        xStreamBufferSend(replay_rx, data, len, 0);
    }
}

void field_programmer_note_line_config(
        uint32_t baud, uint8_t data_bits, uint8_t stop_bits, uint8_t parity)
{
    uint8_t p[7] = {
        (uint8_t)(baud & 0xFF),
        (uint8_t)((baud >> 8) & 0xFF),
        (uint8_t)((baud >> 16) & 0xFF),
        (uint8_t)((baud >> 24) & 0xFF),
        data_bits, stop_bits, parity
    };
    append_record_event(3, p, sizeof(p));
}

void field_programmer_note_modem_lines(bool dtr, bool rts)
{
    uint8_t p[2] = {(uint8_t)(dtr?1:0), (uint8_t)(rts?1:0)};
    append_record_event(4, p, sizeof(p));
}

esp_err_t field_programmer_write_stored_async(void)
{
    if (record_mode.load() != RecordMode::NONE
            || replay_mode.exchange(ReplayMode::WRITE) != ReplayMode::NONE) {
        replay_mode = ReplayMode::NONE;
        return ESP_ERR_INVALID_STATE;
    }
    field_programmer_info_t info{};
    field_programmer_get_info(&info);
    if (!info.image_valid || !info.write_recipe_valid || !usb_bridge_connected()) {
        replay_mode = ReplayMode::NONE;
        return ESP_ERR_INVALID_STATE;
    }
    if (xTaskCreate(write_replay_task, "fp_write", 8192, nullptr, 12, nullptr) != pdPASS) {
        replay_mode = ReplayMode::NONE;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t field_programmer_read_stored_async(void)
{
    if (record_mode.load() != RecordMode::NONE
            || replay_mode.exchange(ReplayMode::READ) != ReplayMode::NONE) {
        replay_mode = ReplayMode::NONE;
        return ESP_ERR_INVALID_STATE;
    }
    field_programmer_info_t info{};
    field_programmer_get_info(&info);
    if (!info.image_valid || !info.read_recipe_valid || !usb_bridge_connected()) {
        replay_mode = ReplayMode::NONE;
        return ESP_ERR_INVALID_STATE;
    }
    if (xTaskCreate(read_replay_task, "fp_read", 8192, nullptr, 12, nullptr) != pdPASS) {
        replay_mode = ReplayMode::NONE;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
