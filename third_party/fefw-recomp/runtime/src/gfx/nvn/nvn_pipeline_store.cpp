// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_pipeline_store.h"

#include <algorithm>
#include <cstring>

#include <zstd.h>

#include "nxrt/log.h"

namespace nxrt::nvn::be::gpu {
namespace {

constexpr const char* kTag = "nvn.pipe";
constexpr char kMagic[8] = {'N', 'X', 'P', 'I', 'P', 'E', 'S', '2'};

struct Header {
    char magic[8];
    PipelineStore::Maker maker;
};

uint32_t checksum_of(const std::vector<char>& blob) {
    uint64_t hash = blob.size();
    for (size_t at = 0; at < blob.size(); at += 8) {
        uint64_t word = 0;
        std::memcpy(&word, blob.data() + at, std::min<size_t>(8, blob.size() - at));
        hash = (hash ^ word) * 0x9e3779b97f4a7c15ull;
        hash ^= hash >> 29;
    }
    return static_cast<uint32_t>(hash >> 32);
}

constexpr int kWindowLog = 24;       // the base and the blob both fit in the window

std::vector<char> pack(const std::vector<char>& blob, const std::vector<char>& base) {
    const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> context(ZSTD_createCCtx(), ZSTD_freeCCtx);
    ZSTD_CCtx_setParameter(context.get(), ZSTD_c_compressionLevel, 3);
    ZSTD_CCtx_setParameter(context.get(), ZSTD_c_windowLog, kWindowLog);
    ZSTD_CCtx_setParameter(context.get(), ZSTD_c_enableLongDistanceMatching, 1);
    ZSTD_CCtx_setParameter(context.get(), ZSTD_c_checksumFlag, 1);          // unpacking with another base fails instead of giving wrong bytes
    ZSTD_CCtx_refPrefix(context.get(), base.data(), base.size());
    std::vector<char> packed(ZSTD_compressBound(blob.size()));
    const size_t size = ZSTD_compress2(context.get(), packed.data(), packed.size(), blob.data(), blob.size());
    packed.resize(ZSTD_isError(size) ? 0 : size);
    return packed;
}

bool unpack(const std::vector<char>& packed, const std::vector<char>& base, std::vector<char>& blob) {
    const unsigned long long blob_size = ZSTD_getFrameContentSize(packed.data(), packed.size());
    if (blob_size == ZSTD_CONTENTSIZE_ERROR || blob_size == ZSTD_CONTENTSIZE_UNKNOWN) return false;
    thread_local const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context(ZSTD_createDCtx(), ZSTD_freeDCtx);
    ZSTD_DCtx_reset(context.get(), ZSTD_reset_session_only);
    ZSTD_DCtx_setParameter(context.get(), ZSTD_d_windowLogMax, kWindowLog);
    ZSTD_DCtx_refPrefix(context.get(), base.data(), base.size());
    blob.resize(blob_size);
    const size_t size = ZSTD_decompressDCtx(context.get(), blob.data(), blob.size(), packed.data(), packed.size());
    return size == blob.size();
}

}  // namespace

void PipelineStore::open(const std::string& path, const Maker& maker, bool writable) {
    std::lock_guard<std::mutex> lk(mu_);
    if (file_.is_open() || path.empty()) return;
    Header wanted = {};
    std::memcpy(wanted.magic, kMagic, sizeof kMagic);
    wanted.maker = maker;
    const auto table_bytes = static_cast<std::streamsize>(kSlots * sizeof(Slot));
    const auto mode = std::ios::binary | std::ios::in | (writable ? std::ios::out : std::ios::openmode{});
    writable_ = writable;
    used_ = 0;
    table_.assign(kSlots, Slot{});

    Header found = {};
    file_.open(path, mode);
    file_.read(reinterpret_cast<char*>(&found), sizeof found);
    file_.read(reinterpret_cast<char*>(table_.data()), table_bytes);
    static_assert(sizeof(Header) == kHeaderBytes);
    for (const Slot& slot : table_) used_ += slot.key != 0;
    bases_ = {};
    const bool same_maker = file_.good() && std::memcmp(&found, &wanted, sizeof found) == 0;
    const bool has_room = used_ < kSlots / 4 * 3;
    bool is_readable = same_maker;                          // every entry is a difference to its base
    if (same_maker) {
        file_.seekg(0, std::ios::end);
        end_ = static_cast<uint64_t>(file_.tellg());
        for (size_t kind = 0; kind < kKinds; ++kind) {
            const Slot* slot = slot_of(base_key(kind));
            const bool has_base = slot && slot->key != 0;
            if (!has_base) continue;
            std::vector<char> base;
            is_readable &= read_locked(base_key(kind), base);
            bases_[kind] = std::make_shared<const std::vector<char>>(base);
        }
    }
    if (has_room && is_readable) {
        NXLOG_I(kTag, "pipeline cache: %zu entries, %llu MiB in %s", used_, static_cast<unsigned long long>(end_ >> 20), path.c_str());
        return;
    }

    file_.close();
    file_.clear();
    table_.assign(writable ? kSlots : 0, Slot{});
    bases_ = {};
    used_ = 0;
    if (!writable) return;
    file_.open(path, mode | std::ios::trunc);
    file_.write(reinterpret_cast<const char*>(&wanted), sizeof wanted);
    file_.write(reinterpret_cast<const char*>(table_.data()), table_bytes);
    file_.flush();
    end_ = kEmptyBytes;
    if (file_.good()) {
        NXLOG_I(kTag, "pipeline cache: new file %s", path.c_str());
        return;
    }
    NXLOG_W(kTag, "pipeline cache: %s cannot be written", path.c_str());
    file_.close();
    file_.clear();
}

void PipelineStore::close() {
    std::lock_guard<std::mutex> lk(mu_);
    file_.close();
    file_.clear();
    table_ = {};
    bases_ = {};
}

bool PipelineStore::is_open() {
    std::lock_guard<std::mutex> lk(mu_);
    return file_.is_open();
}

bool PipelineStore::is_writable() {
    std::lock_guard<std::mutex> lk(mu_);
    return writable_ && file_.is_open();
}

PipelineStore::Slot* PipelineStore::slot_of(uint64_t key) {
    for (size_t probe = 0; probe < table_.size(); ++probe) {
        Slot& slot = table_[(key + probe) & (kSlots - 1)];
        if (slot.key == key || slot.key == 0) return &slot;
    }
    return nullptr;
}

bool PipelineStore::contains(uint64_t key) {
    std::lock_guard<std::mutex> lk(mu_);
    const Slot* slot = slot_of(key);
    return slot && slot->key != 0;
}

bool PipelineStore::read_locked(uint64_t key, std::vector<char>& bytes) {
    const Slot* slot = slot_of(key);
    if (!slot || slot->key == 0 || slot->offset + slot->size > end_) return false;
    bytes.resize(slot->size);
    file_.seekg(static_cast<std::streamoff>(slot->offset));
    file_.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    const bool complete = file_.good();
    file_.clear();
    return complete && checksum_of(bytes) == slot->checksum;
}

bool PipelineStore::find(uint64_t key, Kind kind, std::vector<char>& blob) {
    Base base;
    thread_local std::vector<char> packed;
    bool is_read = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        base = bases_[static_cast<size_t>(kind)];
        is_read = read_locked(key, packed);
    }
    if (!base || !is_read) return false;
    return unpack(packed, *base, blob);
}

void PipelineStore::write_locked(uint64_t key, const std::vector<char>& bytes) {
    Slot* slot = slot_of(key);
    if (!slot || bytes.size() > UINT32_MAX) return;
    const bool is_new = slot->key == 0;
    const bool is_last = !is_new && slot->offset + slot->size == end_;
    const bool fits_in_place = !is_new && (is_last || bytes.size() <= slot->size);
    const Slot entry = {key, fits_in_place ? slot->offset : end_, static_cast<uint32_t>(bytes.size()), checksum_of(bytes)};
    file_.seekp(static_cast<std::streamoff>(entry.offset));
    file_.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file_.seekp(static_cast<std::streamoff>(sizeof(Header) + static_cast<size_t>(slot - table_.data()) * sizeof(Slot)));
    file_.write(reinterpret_cast<const char*>(&entry), sizeof entry);
    file_.flush();
    const bool written = file_.good();
    file_.clear();
    if (!written) return;
    end_ = std::max(end_, entry.offset + entry.size);
    used_ += is_new;
    *slot = entry;
}

void PipelineStore::put(uint64_t key, Kind kind, const std::vector<char>& blob) {
    Base base;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const bool takes_blob = writable_ && file_.is_open() && key != 0 && !blob.empty();
        if (!takes_blob) return;
        Base& kind_base = bases_[static_cast<size_t>(kind)];
        if (!kind_base) {
            kind_base = std::make_shared<const std::vector<char>>(blob);
            write_locked(base_key(static_cast<size_t>(kind)), blob);
        }
        base = kind_base;
    }
    const std::vector<char> packed = pack(blob, *base);
    if (packed.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (file_.is_open()) write_locked(key, packed);
}

}  // namespace nxrt::nvn::be::gpu
