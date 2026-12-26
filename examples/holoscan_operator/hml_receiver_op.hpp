#ifndef HML_RECEIVER_OP_HPP
#define HML_RECEIVER_OP_HPP

/*
 * hml_receiver_op.hpp -- Umbrella header and NVIDIA Holoscan Operator wrapper.
 *
 * Modularized layout:
 *   - hml_tensor_pool.hpp     : reference-counted host/CUDA buffer pool
 *   - hml_receiver_engine.hpp : HmlReceiverEngine interface & config structs
 *   - hml_receiver_engine.cpp : UDP/Verbs polling, tier fallback & DLPack wrap
 *   - hml_receiver_op.hpp     : Holoscan SDK Operator wrapper (HmlReceiverOp)
 */

#include "hml_receiver_engine.hpp"

#if __has_include(<holoscan/holoscan.hpp>)
#include <holoscan/holoscan.hpp>
#define HML_HAVE_HOLOSCAN 1
#else
#define HML_HAVE_HOLOSCAN 0
#endif

#include <memory>
#include <stdexcept>
#include <string>

namespace hml::holoscan_bridge {

#if HML_HAVE_HOLOSCAN
class HmlReceiverOp : public ::holoscan::Operator {
 public:
  HOLOSCAN_OPERATOR_MEMBERS(HmlReceiverOp);

  void setup(::holoscan::OperatorSpec &spec) override {
    spec.param(transport_str_, "transport", "Transport", "verbs or udp", std::string("udp"));
    spec.param(tier_str_, "tier", "Tier", "auto, cpu, gpu_indirect, or gpu_direct",
               std::string("auto"));
    spec.param(qp_type_str_, "qp_type", "QP Type", "rc or uc", std::string("rc"));
    spec.param(port_, "port", "Port", "Data port", static_cast<uint16_t>(55101));
    spec.param(max_frame_bytes_, "max_frame_bytes", "Max Frame Bytes", static_cast<size_t>(65536));
    spec.param(expected_frame_bytes_, "expected_frame_bytes", "Expected Frame Bytes",
               "Fixed frame size for multi-packet RDMA WRITE_WITH_IMM (0 = dynamic)",
               static_cast<size_t>(0));
    spec.param(imm_is_frame_bytes_, "imm_is_frame_bytes", "Immediate Data Is Frame Bytes",
               "Interpret RDMA Immediate Data as total frame byte length", false);
    spec.param(cuda_device_id_, "device_id", "CUDA Device ID", 0);
    spec.param(dev_name_, "dev_name", "RDMA Device Name", "InfiniBand/RoCE HCA name (empty = auto)",
               std::string(""));
    spec.param(remote_qp_, "remote_qp", "Remote QP Number",
               "Peer 24-bit QP number for RDMA connect", static_cast<uint32_t>(0));
    spec.param(remote_psn_, "remote_psn", "Remote PSN", "Peer initial 24-bit PSN",
               static_cast<uint32_t>(0x1000));
    spec.param(remote_gid_, "remote_gid", "Remote GID",
               "Peer IPv4/IPv6/RoCEv2 GID string for RDMA connect", std::string(""));
    spec.param(allow_emulation_, "allow_emulation", "Allow Verbs Emulation",
               "Fall back to in-memory Verbs emulation if no HCA is present", true);
    spec.param(force_emulation_, "force_emulation", "Force Verbs Emulation",
               "Force in-memory Verbs emulation", false);
    spec.output<::holoscan::Tensor>("out_tensor");
  }

  void initialize() override {
    ::holoscan::Operator::initialize();
    ReceiverConfig cfg;
    cfg.transport = (transport_str_.get() == "verbs") ? TransportKind::kVerbs : TransportKind::kUdp;
    if (tier_str_.get() == "gpu_direct") {
      cfg.tier = MemoryTier::kGpuDirect;
    } else if (tier_str_.get() == "gpu_indirect") {
      cfg.tier = MemoryTier::kGpuIndirect;
    } else if (tier_str_.get() == "cpu") {
      cfg.tier = MemoryTier::kCpu;
    } else {
      cfg.tier = MemoryTier::kAuto;
    }
    cfg.qp_type = (qp_type_str_.get() == "uc") ? HML_VERBS_QP_UC : HML_VERBS_QP_RC;
    cfg.udp_port = port_.get();
    cfg.max_frame_bytes = max_frame_bytes_.get();
    cfg.expected_frame_bytes = expected_frame_bytes_.get();
    cfg.imm_is_frame_bytes = imm_is_frame_bytes_.get();
    cfg.cuda_device_id = cuda_device_id_.get();
    cfg.dev_name = dev_name_.get();
    cfg.remote_qp = remote_qp_.get();
    cfg.remote_psn = remote_psn_.get();
    cfg.allow_emulation = allow_emulation_.get();
    cfg.force_emulation = force_emulation_.get();

    const std::string gid_str = remote_gid_.get();
    if (!gid_str.empty() && !parse_gid_string(gid_str, cfg.remote_gid)) {
      throw std::invalid_argument("HmlReceiverOp: invalid remote_gid '" + gid_str + "'");
    }

    engine_ = std::make_unique<HmlReceiverEngine>(cfg);
    if (!engine_->initialize()) {
      throw std::runtime_error("HmlReceiverOp: Failed to initialize receiver engine");
    }
  }

  void stop() override {
    if (engine_) engine_->shutdown();
  }

  bool connect_verbs_qp(uint32_t remote_qp, const uint8_t *remote_gid, uint32_t remote_psn) {
    return engine_ ? engine_->connect_verbs_qp(remote_qp, remote_gid, remote_psn) : false;
  }

  bool get_verbs_info(hml_verbs_info *info) const {
    return engine_ ? engine_->get_verbs_info(info) : false;
  }

  void compute(::holoscan::InputContext &, ::holoscan::OutputContext &op_output,
               ::holoscan::ExecutionContext &) override {
    auto *dl_tensor = engine_->poll_frame(10);
    if (dl_tensor) {
      auto dl_ctx = detail::make_holoscan_dl_context<::holoscan::DLManagedTensorContext>(dl_tensor);
      auto tensor = std::make_shared<::holoscan::Tensor>(dl_ctx);
      op_output.emit(tensor, "out_tensor");
    }
  }

 private:
  ::holoscan::Parameter<std::string> transport_str_;
  ::holoscan::Parameter<std::string> tier_str_;
  ::holoscan::Parameter<std::string> qp_type_str_;
  ::holoscan::Parameter<uint16_t> port_;
  ::holoscan::Parameter<size_t> max_frame_bytes_;
  ::holoscan::Parameter<size_t> expected_frame_bytes_;
  ::holoscan::Parameter<bool> imm_is_frame_bytes_;
  ::holoscan::Parameter<int> cuda_device_id_;
  ::holoscan::Parameter<std::string> dev_name_;
  ::holoscan::Parameter<uint32_t> remote_qp_;
  ::holoscan::Parameter<uint32_t> remote_psn_;
  ::holoscan::Parameter<std::string> remote_gid_;
  ::holoscan::Parameter<bool> allow_emulation_;
  ::holoscan::Parameter<bool> force_emulation_;
  std::unique_ptr<HmlReceiverEngine> engine_;
};
#endif  // HML_HAVE_HOLOSCAN

}  // namespace hml::holoscan_bridge

#endif  // HML_RECEIVER_OP_HPP
