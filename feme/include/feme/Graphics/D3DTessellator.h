//===- D3DTessellator.h - Direct3D 11 reference tessellator -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares feme::graphics::tessellateD3D, a tessellator whose
// domain points and primitive order reproduce the Direct3D 11 reference
// tessellator bit for bit: factors are clamped, rounded and converted to
// 16.16 fixed point, points are placed by the fixed-point "ruler function"
// split of each half edge, rings are generated clockwise from the U == 0
// edge and stitched in the reference's order. Stock WARP implements that
// tessellator, so the WARP runtime opts into this one through
// `TessellationState::D3DReference`; the API-neutral `tessellate` in
// Tessellator.h stays the default for every other frontend.
//
// The implementation depends only on the C++ standard library so the
// Windows adapter probes can build it as their analytic oracle.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_GRAPHICS_D3DTESSELLATOR_H
#define FEME_GRAPHICS_D3DTESSELLATOR_H

#include "feme/Graphics/Tessellator.h"

namespace feme::graphics {

/// Tessellates one patch the way the Direct3D 11 reference tessellator
/// does. Factor slots follow `TessFactors`, except that for `Isoline`
/// `Edges[0]` is the line detail and `Edges[1]` the line density, the
/// order of `SV_TessFactor`. An edge factor that is not greater than zero
/// (including NaN) culls the patch. `Pow2` partitioning tessellates as
/// `Integer`, as the reference hardware tessellator does. `Line` output
/// is only meaningful for `Isoline`; for the other domains it lists the
/// points in order, as the reference does. For `Triangle`, `W` is
/// `1 - U - V` evaluated in single precision.
TessellatedPatch tessellateD3D(TessellatorDomain Domain,
                               TessPartitioning Partitioning,
                               TessOutputPrimitive OutputPrimitive,
                               const TessFactors &Factors);

} // namespace feme::graphics

#endif // FEME_GRAPHICS_D3DTESSELLATOR_H
