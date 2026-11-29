//===- BCSamplingBridge.cpp - Vulkan BC bridge compatibility wrappers
//-------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "BCSamplingBridge.h"

feme::vulkan::BCSamplingTarget
feme::vulkan::bcSamplingTarget(feme::cpu::ResourceFormat Format) {
  return feme::image::bcSamplingTarget(Format);
}

void feme::vulkan::decodeBCBlock(feme::cpu::ResourceFormat Format,
                                 const uint8_t *Block, uint8_t *Output) {
  feme::image::decodeBCBlock(Format, Block, Output);
}
