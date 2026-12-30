// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

struct ID3D12Device;

namespace resolve_dlss5 {
std::vector<float> densifyFlow(std::span<const int16_t> sparse, int sw, int sh, int w, int h,
                               int grid, float scaleX, float scaleY);
class AmdFlow {
   public:
    AmdFlow();
    ~AmdFlow();
    void setSharedDevice(ID3D12Device* device);
    void reset() noexcept;
    std::vector<float> estimate(const std::vector<unsigned char>& current,
                                const std::vector<unsigned char>& previous, int w, int h,
                                int quality);

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    ID3D12Device* sharedDevice_ = nullptr;
};
}  // namespace resolve_dlss5
