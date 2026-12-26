#ifndef HML_AI_INGEST_RECEIVER_OP_COMPAT_HPP
#define HML_AI_INGEST_RECEIVER_OP_COMPAT_HPP

/*
 * Compatibility header forwarding to the canonical pooled, dual-transport
 * (UDP / Verbs RoCEv2), three-tier (CPU / GPU-Indirect / GPU-Direct) Holoscan
 * operator in examples/holoscan_operator/hml_receiver_op.hpp.
 *
 * The previous standalone UDP-only duplicate was consolidated so there is a
 * single maintained operator implementation.
 */

#include "../holoscan_operator/hml_receiver_op.hpp"

#if HML_HAVE_HOLOSCAN
namespace holoscan::ops {

using HmlReceiverOp = hml::holoscan_bridge::HmlReceiverOp;

}  // namespace holoscan::ops
#endif  // HML_HAVE_HOLOSCAN

#endif  // HML_AI_INGEST_RECEIVER_OP_COMPAT_HPP
