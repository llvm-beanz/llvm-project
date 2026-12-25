//===- BuildInput.cpp - Acceleration structure build inputs --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/RayTracing/BuildInput.h"

#include "llvm/Support/ErrorHandling.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace llvm;
using namespace feme::raytracing;

unsigned feme::raytracing::getVertexFormatSize(VertexFormat Format) {
  switch (Format) {
  case VertexFormat::R32G32Float:
    return 8;
  case VertexFormat::R32G32B32Float:
    return 12;
  case VertexFormat::R16G16Float:
  case VertexFormat::R16G16SNorm:
  case VertexFormat::R16G16UNorm:
  case VertexFormat::R10G10B10A2UNorm:
  case VertexFormat::R8G8B8A8UNorm:
  case VertexFormat::R8G8B8A8SNorm:
    return 4;
  case VertexFormat::R16G16B16A16Float:
  case VertexFormat::R16G16B16A16SNorm:
  case VertexFormat::R16G16B16A16UNorm:
    return 8;
  case VertexFormat::R8G8UNorm:
  case VertexFormat::R8G8SNorm:
    return 2;
  }
  llvm_unreachable("unknown vertex format");
}

unsigned feme::raytracing::getVertexPositionSize(VertexFormat Format) {
  switch (Format) {
  case VertexFormat::R16G16B16A16Float:
  case VertexFormat::R16G16B16A16SNorm:
  case VertexFormat::R16G16B16A16UNorm:
    return 6;
  case VertexFormat::R8G8B8A8UNorm:
  case VertexFormat::R8G8B8A8SNorm:
    return 3;
  default:
    return getVertexFormatSize(Format);
  }
}

static float halfToFloat(uint16_t H) {
  uint32_t Sign = uint32_t(H & 0x8000) << 16;
  uint32_t Exponent = (H >> 10) & 0x1F;
  uint32_t Mantissa = H & 0x3FF;
  uint32_t Bits;
  if (Exponent == 0x1F) {
    Bits = Sign | 0x7F800000 | (Mantissa << 13);
  } else if (Exponent != 0) {
    Bits = Sign | ((Exponent + 112) << 23) | (Mantissa << 13);
  } else if (Mantissa == 0) {
    Bits = Sign;
  } else {
    // Subnormal half: renormalize.
    Exponent = 113;
    while (!(Mantissa & 0x400)) {
      Mantissa <<= 1;
      --Exponent;
    }
    Bits = Sign | (Exponent << 23) | ((Mantissa & 0x3FF) << 13);
  }
  float F;
  std::memcpy(&F, &Bits, sizeof(F));
  return F;
}

template <typename T> static T load(const uint8_t *Bytes, unsigned Index) {
  T V;
  std::memcpy(&V, Bytes + Index * sizeof(T), sizeof(T));
  return V;
}

static float snorm(int32_t V, int32_t Max) {
  return std::max(float(V) / float(Max), -1.0f);
}

std::array<float, 3> feme::raytracing::decodeVertex(VertexFormat Format,
                                                    const uint8_t *Bytes) {
  switch (Format) {
  case VertexFormat::R32G32Float:
    return {load<float>(Bytes, 0), load<float>(Bytes, 1), 0.0f};
  case VertexFormat::R32G32B32Float:
    return {load<float>(Bytes, 0), load<float>(Bytes, 1),
            load<float>(Bytes, 2)};
  case VertexFormat::R16G16Float:
    return {halfToFloat(load<uint16_t>(Bytes, 0)),
            halfToFloat(load<uint16_t>(Bytes, 1)), 0.0f};
  case VertexFormat::R16G16B16A16Float:
    return {halfToFloat(load<uint16_t>(Bytes, 0)),
            halfToFloat(load<uint16_t>(Bytes, 1)),
            halfToFloat(load<uint16_t>(Bytes, 2))};
  case VertexFormat::R16G16SNorm:
    return {snorm(load<int16_t>(Bytes, 0), 32767),
            snorm(load<int16_t>(Bytes, 1), 32767), 0.0f};
  case VertexFormat::R16G16B16A16SNorm:
    return {snorm(load<int16_t>(Bytes, 0), 32767),
            snorm(load<int16_t>(Bytes, 1), 32767),
            snorm(load<int16_t>(Bytes, 2), 32767)};
  case VertexFormat::R16G16B16A16UNorm:
    return {load<uint16_t>(Bytes, 0) / 65535.0f,
            load<uint16_t>(Bytes, 1) / 65535.0f,
            load<uint16_t>(Bytes, 2) / 65535.0f};
  case VertexFormat::R16G16UNorm:
    return {load<uint16_t>(Bytes, 0) / 65535.0f,
            load<uint16_t>(Bytes, 1) / 65535.0f, 0.0f};
  case VertexFormat::R10G10B10A2UNorm: {
    uint32_t V = load<uint32_t>(Bytes, 0);
    return {(V & 0x3FF) / 1023.0f, ((V >> 10) & 0x3FF) / 1023.0f,
            ((V >> 20) & 0x3FF) / 1023.0f};
  }
  case VertexFormat::R8G8B8A8UNorm:
    return {Bytes[0] / 255.0f, Bytes[1] / 255.0f, Bytes[2] / 255.0f};
  case VertexFormat::R8G8UNorm:
    return {Bytes[0] / 255.0f, Bytes[1] / 255.0f, 0.0f};
  case VertexFormat::R8G8B8A8SNorm:
    return {snorm(int8_t(Bytes[0]), 127), snorm(int8_t(Bytes[1]), 127),
            snorm(int8_t(Bytes[2]), 127)};
  case VertexFormat::R8G8SNorm:
    return {snorm(int8_t(Bytes[0]), 127), snorm(int8_t(Bytes[1]), 127), 0.0f};
  }
  llvm_unreachable("unknown vertex format");
}

InstanceDesc feme::raytracing::makeInstanceDesc(
    const std::array<float, 12> &Transform, uint32_t InstanceId, uint32_t Mask,
    uint32_t SbtOffset, uint32_t Flags, uint64_t Blas) {
  InstanceDesc D;
  std::memcpy(D.Transform, Transform.data(), sizeof(D.Transform));
  D.InstanceIdAndMask = (InstanceId & 0xFFFFFF) | ((Mask & 0xFF) << 24);
  D.SbtOffsetAndFlags = (SbtOffset & 0xFFFFFF) | ((Flags & 0xFF) << 24);
  D.AccelerationStructure = Blas;
  return D;
}

static Error inputError(const Twine &Message) {
  return createStringError(inconvertibleErrorCode(),
                           "invalid acceleration structure build input: " +
                               Message);
}

Error feme::raytracing::validateBuildInputs(const BuildInputs &Inputs) {
  if (Inputs.Flags & ~BuildKnownFlags)
    return inputError("unknown build flags");
  if (Inputs.Kind == StructureKind::TopLevel) {
    if (!Inputs.Geometries.empty())
      return inputError("top level build with geometries");
    if (Inputs.Instances.Count > MaxInstanceCount)
      return inputError("too many instances");
    if (Inputs.Instances.Layout != InstanceLayout::Array &&
        Inputs.Instances.Layout != InstanceLayout::ArrayOfPointers)
      return inputError("bad instance layout");
    return Error::success();
  }
  if (Inputs.Kind != StructureKind::BottomLevel)
    return inputError("bad structure kind");
  if (Inputs.Geometries.size() > MaxGeometryCount)
    return inputError("too many geometries");
  uint64_t Primitives = 0;
  for (const GeometryDesc &G : Inputs.Geometries) {
    if (G.Type != GeometryType::Triangles && G.Type != GeometryType::AABBs)
      return inputError("bad geometry type");
    if (G.Type != Inputs.Geometries.front().Type)
      return inputError("bottom level geometries of mixed types");
    if (G.Flags & ~GeometryKnownFlags)
      return inputError("unknown geometry flags");
    if (G.Type == GeometryType::Triangles) {
      if (static_cast<uint32_t>(G.Triangles.Format) >= VertexFormatCount)
        return inputError("bad vertex format");
      if (static_cast<uint32_t>(G.Triangles.Indices) >
          static_cast<uint32_t>(IndexFormat::UInt32))
        return inputError("bad index format");
      if (G.Omm.Enabled && static_cast<uint32_t>(G.Omm.IndexFormat) >
                               static_cast<uint32_t>(OmmIndexFormat::UInt32))
        return inputError("bad opacity micromap index format");
    } else if (G.Omm.Enabled) {
      return inputError("opacity micromap linkage on AABBs");
    }
    Primitives += G.getPrimitiveCount();
  }
  if (Primitives > MaxPrimitiveCount)
    return inputError("too many primitives");
  return Error::success();
}
