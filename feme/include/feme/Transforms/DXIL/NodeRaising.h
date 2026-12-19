//===- NodeRaising.h - Raise DXIL work-graph node operations ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Shader Model 6.8 work-graph node shaders raise to compute entries whose node
// operations read and write synthetic byte-address UAVs in a reserved binding
// space. A scheduler (the WARP runtime's work-graph executor) binds them per
// group launch:
//
//   register 0      the launch state laid out below
//   register 1      the group's input records, packed at the record size
//   register 2 + o  output o's records for the group, packed at the record
//                   size and shared by every index of an output array
//
// Every offset a shader derives from an index is selected to
// `OutOfBoundsOffset` when the index is out of range, so a bad index reads
// zero or writes nothing instead of touching other state. See "Work graphs"
// in feme/docs/FeMeCPUDesign.md.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_DXIL_NODERAISING_H
#define FEME_TRANSFORMS_DXIL_NODERAISING_H

#include <cstdint>

namespace llvm {
class Module;
} // namespace llvm

namespace feme::dxil::node {

/// D3D reserves register spaces 0xFFFFFFF0 and above for drivers.
constexpr std::uint32_t BindingSpace = 0xFFFFFFF8;
constexpr std::uint32_t LaunchStateRegister = 0;
constexpr std::uint32_t InputRecordsRegister = 1;
constexpr std::uint32_t FirstOutputRegister = 2;

/// Launch-state header fields, as byte offsets of 32-bit words.
enum LaunchField : std::uint32_t {
  InputRecordCount = 0,
  RemainingRecursionLevels = 4,
  FinishedCrossGroupSharing = 8,
  ClaimCapacity = 12,
  ClaimOffset = 16,
  LogCapacity = 20,
  LogCount = 24,
  LogOffset = 28,
  /// Set when a group-uniform call finds no claim slot.
  Overflow = 32,
};

/// Each output has a 16-byte entry at `OutputTableOffset + 16 * Output`:
/// its record counter, the number of array indices, and the byte offset of
/// one 32-bit validity word per index (nonzero when the index names a node).
constexpr std::uint32_t OutputTableOffset = 64;
constexpr std::uint32_t OutputEntrySize = 16;
enum OutputField : std::uint32_t {
  OutputCounter = 0,
  OutputArrayCount = 4,
  OutputValidOffset = 8,
};

/// Group-uniform calls take the claim slot of their sequence number in the
/// group: {claim count, first record}. The first thread to claim a slot
/// performs the call and publishes its result to the rest.
constexpr std::uint32_t ClaimSize = 8;

/// A group appends one log entry per allocation (or count increment) of at
/// least one record, in allocation order.
struct LogEntry {
  std::uint32_t Output;
  std::uint32_t ArrayIndex;
  std::uint32_t FirstRecord;
  std::uint32_t RecordCount;
};
constexpr std::uint32_t LogEntrySize = sizeof(LogEntry);

/// An offset past any buffer the scheduler binds.
constexpr std::uint32_t OutOfBoundsOffset = 0xFFFFFFF0;

/// The function attribute naming a node entry's launch type (`broadcasting`,
/// `coalescing` or `thread`).
inline const char *getLaunchAttrName() { return "feme.node.launch"; }

/// Rewrites the work-graph operations (DXIL opcodes 238 to 243 and 246 to 253)
/// of every node entry in \p M onto the synthetic bindings above. Operations
/// whose handles cannot be traced to their creation stay unraised. Returns
/// whether \p M changed.
bool raiseNodeOps(llvm::Module &M);

} // namespace feme::dxil::node

#endif // FEME_TRANSFORMS_DXIL_NODERAISING_H
