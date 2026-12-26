#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace starlet::disc {

// what() is a sentence for the user.
class DiscError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Reads of one image may run concurrently.
class DiscImage {
public:
    virtual ~DiscImage() = default;
    // Of the original disc.
    virtual std::uint64_t size() const noexcept = 0;
    // Fills all of output or throws DiscError.
    virtual void read(std::uint64_t offset, void* output, std::size_t size) = 0;
};

// A plain disc copy (.iso, .gcm). size() is the file size, which is smaller for a trimmed copy.
class IsoImage final : public DiscImage {
public:
    explicit IsoImage(const std::string& path);
    ~IsoImage() override;
    IsoImage(const IsoImage&) = delete;
    IsoImage& operator=(const IsoImage&) = delete;

    std::uint64_t size() const noexcept override { return size_; }
    void read(std::uint64_t offset, void* output, std::size_t size) override;

private:
    int fd_ = -1;
    std::uint64_t size_ = 0;
};

// The padding generator of GameCube and Wii discs, from a 68-byte seed. Its output restarts at every
// 0x8000-byte boundary.
class JunkGenerator {
public:
    explicit JunkGenerator(const std::uint8_t* seed);
    void skip(std::size_t bytes);
    void generate(std::uint8_t* output, std::size_t bytes);

private:
    void forward();
    std::array<std::uint32_t, 521> buffer_{};
    std::size_t position_ = 0;
};

// wia_part_data_t, in 0x8000-byte disc sectors.
struct WiaPartitionData {
    std::uint32_t first_sector = 0, sectors = 0, group = 0, groups = 0;
};
struct WiaPartition {
    WiaPartitionData data[2];
};

// WIA 1.00 and RVZ images (Dolphin's docs/WiaAndRvz.md), uncompressed or with Zstandard.
class WiaImage final : public DiscImage {
public:
    explicit WiaImage(const std::string& path);
    ~WiaImage() override;
    WiaImage(const WiaImage&) = delete;
    WiaImage& operator=(const WiaImage&) = delete;

    bool rvz() const noexcept;
    bool wii() const noexcept;
    std::uint64_t size() const noexcept override;
    // Refuses Wii partition data.
    void read(std::uint64_t offset, void* output, std::size_t size) override;

    const std::vector<WiaPartition>& partitions() const noexcept;
    // Offsets count the decrypted data without its hashes, from the partition's first data sector.
    void read_partition(std::size_t partition, std::uint64_t offset, void* output, std::size_t size);
    std::uint64_t partition_data_size(std::size_t partition) const;
    // The DATA partition's index in partitions().
    std::size_t data_partition();

private:
    struct State;
    std::unique_ptr<State> state_;
};

// By signature or magic word, otherwise by the extension (.wia, .rvz, .iso, .gcm).
std::unique_ptr<DiscImage> open_disc_image(const std::string& path);

// The game's own file system: the whole disc on GameCube, the DATA partition on Wii. Offsets count from
// boot.bin. A Wii volume needs a WIA or RVZ image, since an ISO keeps the partition encrypted.
class GameVolume {
public:
    explicit GameVolume(DiscImage& image);

    DiscImage& image() const noexcept { return image_; }
    bool wii() const noexcept { return wia_ != nullptr; }
    // boot.bin and the FST store offsets shifted right by this.
    unsigned shift() const noexcept { return wii() ? 2 : 0; }
    std::uint64_t size() const;
    void read(std::uint64_t offset, void* output, std::size_t size);

    std::array<std::uint8_t, 0x440> boot();
    std::vector<std::uint8_t> main_dol();
    std::vector<std::uint8_t> fst();

private:
    DiscImage& image_;
    WiaImage* wia_ = nullptr;
    std::size_t partition_ = 0;
};

} // namespace starlet::disc
