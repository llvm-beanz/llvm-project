// RUN: %clang_cc1 -finclude-default-header -triple dxil-pc-shadermodel5.0-library -verify %s
// Wave intrinsics are unavailable before ShaderModel 6.0.

[shader("compute")]
[numthreads(8,8,1)]
void foo() {
    // expected-error@#WaveActiveCountBits {{'WaveActiveCountBits' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveActiveCountBits' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    unsigned tmp = hlsl::WaveActiveCountBits(1); // #WaveActiveCountBits

    // expected-error@#WaveActiveMax {{'WaveActiveMax<float>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveActiveMax<float>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    float a = hlsl::WaveActiveMax(1.0f); // #WaveActiveMax

    // expected-error@#WaveActiveMin {{'WaveActiveMin<float>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveActiveMin<float>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    float b = hlsl::WaveActiveMin(1.0f); // #WaveActiveMin

    // expected-error@#WaveActiveProduct {{'WaveActiveProduct<float>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveActiveProduct<float>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    float c = hlsl::WaveActiveProduct(1.0f); // #WaveActiveProduct

    // expected-error@#WaveActiveSum {{'WaveActiveSum<float>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveActiveSum<float>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    float d = hlsl::WaveActiveSum(1.0f); // #WaveActiveSum

    // expected-error@#WavePrefixProduct {{'WavePrefixProduct<float>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WavePrefixProduct<float>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    float e = hlsl::WavePrefixProduct(1.0f); // #WavePrefixProduct

    // expected-error@#WavePrefixSum {{'WavePrefixSum<float>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WavePrefixSum<float>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    float f = hlsl::WavePrefixSum(1.0f); // #WavePrefixSum

    // expected-error@#WaveReadLaneAt {{'WaveReadLaneAt<float>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveReadLaneAt<float>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    float g = hlsl::WaveReadLaneAt(1.0f, 0u); // #WaveReadLaneAt

    // expected-error@#WaveReadLaneFirst {{'WaveReadLaneFirst<float>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveReadLaneFirst<float>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    float first = hlsl::WaveReadLaneFirst(1.0f); // #WaveReadLaneFirst

    // Half specializations retain the intrinsic's availability without native half.
    // expected-error@#WaveActiveMax_half {{'WaveActiveMax<half>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveActiveMax<half>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    half h = hlsl::WaveActiveMax((half)1.0); // #WaveActiveMax_half

    // expected-error@#WaveReadLaneAt_half {{'WaveReadLaneAt<half>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveReadLaneAt<half>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    half i = hlsl::WaveReadLaneAt((half)1.0, 0u); // #WaveReadLaneAt_half

    // expected-error@#WaveReadLaneFirst_half {{'WaveReadLaneFirst<half>' is only available on Shader Model 6.0 or newer}}
    // expected-note@hlsl/hlsl_alias_intrinsics_gen.inc:* {{'WaveReadLaneFirst<half>' has been marked as being introduced in Shader Model 6.0 here, but the deployment target is Shader Model 5.0}}
    half j = hlsl::WaveReadLaneFirst((half)1.0); // #WaveReadLaneFirst_half
}
