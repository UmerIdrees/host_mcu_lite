#ifndef HML_TENSOR_POOL_HPP
#define HML_TENSOR_POOL_HPP

/*
 * hml_tensor_pool.hpp -- Reference-counted buffer pool for DLPack tensors.
 *
 * Each emitted DLManagedTensor owns an independent TensorBufferBlock backed by
 * either host RAM (kDLCPU) or CUDA device memory (kDLCUDA). When the tensor's
 * DLPack deleter runs:
 *   - If the originating pool is still alive and below max_cached_, the block
 *     is recycled for steady-state zero-allocation streaming.
 *   - If HmlReceiverEngine has already shut down, the block frees its own
 *     backing memory cleanly (preventing use-after-free and buffer aliasing).
 */

#include "hml_dlpack.hpp"

#include <cstddef>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <vector>

#ifndef HML_HAVE_CUDA
#if __has_include(<cuda_runtime.h>)
#include <cuda_runtime.h>
#define HML_HAVE_CUDA 1
#else
#define HML_HAVE_CUDA 0
#endif
#endif

namespace hml::holoscan_bridge {

enum class MemoryTier {
  kAuto,
  kCpu,
  kGpuIndirect,
  kGpuDirect
};

class TensorBufferPool;

struct TensorBufferBlock {
  void *ptr = nullptr;
  size_t capacity = 0;
  hml::dlpack::DLDeviceType dev_type = hml::dlpack::kDLCPU;
  int dev_id = 0;
  bool cuda_pinned = false;
  std::weak_ptr<TensorBufferPool> pool;

  TensorBufferBlock() = default;
  TensorBufferBlock(const TensorBufferBlock &) = delete;
  TensorBufferBlock &operator=(const TensorBufferBlock &) = delete;

  ~TensorBufferBlock() {
    if (!ptr) return;
#if HML_HAVE_CUDA
    if (dev_type == hml::dlpack::kDLCUDA) {
      (void)cudaSetDevice(dev_id);
      cudaFree(ptr);
    } else if (cuda_pinned) {
      cudaFreeHost(ptr);
    } else {
      std::free(ptr);
    }
#else
    std::free(ptr);
#endif
    ptr = nullptr;
  }
};

class TensorBufferPool : public std::enable_shared_from_this<TensorBufferPool> {
 public:
  TensorBufferPool(size_t block_bytes, hml::dlpack::DLDeviceType dev_type, int dev_id = 0,
                   size_t max_cached = 16)
      : block_bytes_(block_bytes),
        dev_type_(dev_type),
        dev_id_(dev_id),
        max_cached_(max_cached) {}

  TensorBufferBlock *acquire() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!free_list_.empty()) {
        TensorBufferBlock *blk = free_list_.back().release();
        free_list_.pop_back();
        return blk;
      }
    }

    auto blk = std::make_unique<TensorBufferBlock>();
    blk->capacity = block_bytes_;
    blk->dev_type = dev_type_;
    blk->dev_id = dev_id_;
    blk->pool = weak_from_this();

#if HML_HAVE_CUDA
    if (dev_type_ == hml::dlpack::kDLCUDA) {
      if (cudaSetDevice(dev_id_) != cudaSuccess ||
          cudaMalloc(&blk->ptr, block_bytes_) != cudaSuccess || !blk->ptr) {
        return nullptr;
      }
    } else {
      blk->ptr = std::malloc(block_bytes_);
      if (!blk->ptr) return nullptr;
    }
#else
    if (dev_type_ == hml::dlpack::kDLCUDA) {
      return nullptr;
    }
    blk->ptr = std::malloc(block_bytes_);
    if (!blk->ptr) return nullptr;
#endif
    return blk.release();
  }

  static void release_block(void *raw) {
    auto *blk = static_cast<TensorBufferBlock *>(raw);
    if (!blk) return;
    auto pool = blk->pool.lock();
    if (pool) {
      std::lock_guard<std::mutex> lk(pool->mu_);
      if (pool->free_list_.size() < pool->max_cached_) {
        pool->free_list_.emplace_back(blk);
        return;
      }
    }
    delete blk;
  }

 private:
  size_t block_bytes_;
  hml::dlpack::DLDeviceType dev_type_;
  int dev_id_;
  size_t max_cached_;
  std::mutex mu_;
  std::vector<std::unique_ptr<TensorBufferBlock>> free_list_;
};

}  // namespace hml::holoscan_bridge

#endif  // HML_TENSOR_POOL_HPP
