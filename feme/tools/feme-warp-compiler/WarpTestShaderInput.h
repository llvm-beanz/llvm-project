//===- WarpTestShaderInput.h - Borrowed shader fixture programs ----*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPTESTSHADERINPUT_H
#define FEME_TOOLS_WARPTESTSHADERINPUT_H

#include "WarpCompilerProtocol.h"

#include <cstddef>
#include <cstring>

namespace feme::warp::test {
/// Select borrowed fixture words, not production container/root validation.
inline bool selectShaderProgram(const void *Data, std::size_t Bytes, bool DXIL,
                                const std::uint32_t *&Words,
                                std::uint32_t &Count) {
  Words = nullptr;
  Count = 0;
  if (!Data || Bytes < 8 || Bytes % 4 || Bytes / 4 > transport::MaxWords)
    return false;
  auto *Container = static_cast<const std::uint32_t *>(Data);
  if (!DXIL && std::memcmp(Container, "DXBC", 4)) {
    if (Container[1] != Bytes / 4)
      return false;
    Words = Container;
    Count = Bytes / 4;
    return true;
  }
  if (Bytes < 32 || std::memcmp(Container, "DXBC", 4) ||
      Container[7] > Bytes / 4 - 8)
    return false;
  const std::uint32_t *Found = nullptr;
  std::uint32_t FoundCount = 0;
  for (std::uint32_t I = 0; I < Container[7]; ++I) {
    auto Offset = Container[8 + I];
    if (Offset % 4 || Offset > Bytes - 8)
      return false;
    auto *Chunk = Container + Offset / 4;
    bool Match = DXIL ? !std::memcmp(Chunk, "DXIL", 4)
                      : (!std::memcmp(Chunk, "SHDR", 4) ||
                         !std::memcmp(Chunk, "SHEX", 4));
    if (!Match)
      continue;
    if (Found || !Chunk[1] || Chunk[1] % 4 || Chunk[1] > Bytes - Offset - 8)
      return false;
    Found = Chunk + 2;
    FoundCount = Chunk[1] / 4;
  }
  if (!Found || FoundCount < 2)
    return false;
  Words = Found;
  Count = FoundCount;
  return true;
}
} // namespace feme::warp::test

#endif
