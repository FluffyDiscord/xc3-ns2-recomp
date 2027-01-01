// SPDX-License-Identifier: GPL-3.0-or-later
// One file of blobs by 64-bit key: the compiled pipelines ([nvn] pipeline_cache).
//
// File: a header with the maker (GPU and driver), a hash table of fixed size, then the blobs. The table is held in memory (6 MiB), so a lookup is one
// probe and one read of that blob; nothing else of the file is loaded. A new blob is written at once: there is no save step. A file of
// another maker or with a full table is started again; a blob that fails its checksum counts as not there.
//
// The first blob of a kind is that kind's base: every blob is stored as its zstd difference to it. A driver cache of one pipeline is 2 MiB on
// NVIDIA, nearly all of it one dictionary, and the dictionary of shader parts differs from the one of whole pipelines.
#pragma once

#include <array>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace nxrt::nvn::be::gpu {

class PipelineStore {
public:
    using Maker = std::array<uint32_t, 8>;
    enum class Kind : uint8_t { Whole, Part };
    void open(const std::string& path, const Maker& maker, bool writable);
    void close();
    bool is_open();
    bool is_writable();
    bool contains(uint64_t key);
    bool find(uint64_t key, Kind kind, std::vector<char>& blob);     // false when the key is not there; a reused `blob` keeps its memory
    void put(uint64_t key, Kind kind, const std::vector<char>& blob);

private:
    using Base = std::shared_ptr<const std::vector<char>>;
    struct Slot {
        uint64_t key = 0;                                 // 0: free
        uint64_t offset = 0;
        uint32_t size = 0;
        uint32_t checksum = 0;
    };
    static constexpr size_t kSlots = size_t{1} << 18;
    static constexpr size_t kHeaderBytes = sizeof(char[8]) + sizeof(Maker);
    static constexpr size_t kKinds = 2;
    static constexpr uint64_t base_key(size_t kind) { return 1 + kind; }
    bool read_locked(uint64_t key, std::vector<char>& bytes);
    void write_locked(uint64_t key, const std::vector<char>& bytes);
    Slot* slot_of(uint64_t key);                          // the key's slot or the free one it would take; null when the table is full

    std::mutex mu_;
    std::fstream file_;
    std::vector<Slot> table_;
    std::array<Base, kKinds> bases_;                      // null until the first blob of that kind
    uint64_t end_ = 0;
    size_t used_ = 0;
    bool writable_ = false;

public:
    static constexpr uint64_t kEmptyBytes = kHeaderBytes + kSlots * sizeof(Slot);     // a file without a blob
};

}  // namespace nxrt::nvn::be::gpu
