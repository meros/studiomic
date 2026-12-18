{
  lib,
  stdenv,
  fetchFromGitHub,
  cmake,
}:

# The DPDFNet authors' optimized C runtime (Ceva, Apache-2.0): the two 48 kHz
# models as W7A8 (7-bit weights, 8-bit activations) integer kernels, AVX2 with
# AVX-VNNI variants chosen at run time. It runs one 10 ms spectral hop per call
# with no allocation, on state the caller owns, so it is safe to call from the
# PipeWire real-time thread. On this project's recording it matches ONNX Runtime
# on the quality model (docs/design.md) at about a fifth of the CPU.
#
# Upstream: ceva-ip/DPDFNet, directory optimized_inference/. HushMic vendors the
# same files unmodified. $out/share/dpdfnet/models/<model>/weights.f32 holds the
# packed weights, checked against the SHA-256 in each manifest.json at load.

let
  rev = "afa8292f3b8083c3daadd06dbcfe4ff877dd3172";
in
stdenv.mkDerivation (finalAttrs: {
  pname = "dpdfnet-native";
  version = "0-unstable-${lib.substring 0 7 rev}";

  src = fetchFromGitHub {
    owner = "ceva-ip";
    repo = "DPDFNet";
    inherit rev;
    hash = "sha256-qNrxaubVT6oG+BRsvi/ImJPj5O2JeDvCAZCzhj/c1Qo=";
  };
  sourceRoot = "${finalAttrs.src.name}/optimized_inference";

  nativeBuildInputs = [ cmake ];
  cmakeFlags = [ (lib.cmakeBool "BUILD_SHARED_LIBS" true) ];
  # Only the library: the benchmarks, tools and tests are not installed.
  cmakeBuildFlags = [
    "--target"
    "dpdfnet"
  ];

  # Vectorize the five 256-wide decoder GRUs with the existing AVX2 sigmoid8/tanh8
  # polynomials for both models (removing 3,840 scalar libm calls per 10 ms hop;
  # max abs diff < 1.5e-5 after 600 hops) and compile the hot graph/op translation
  # units with -mavx2 -mfma. runtime.c and dpdf_dprnn.c stay baseline x86-64 so
  # dpdfnet_cpu_supported() stays safe to call on CPUs without AVX2/FMA.
  postPatch = ''
        substituteInPlace src/common/avx2.c \
          --replace-fail '#if DPDF_MODEL_SIZE == 2' '#if 1' \
          --replace-fail 'void dpdf_generated_gru256_exact_avx2(const float *a,const float *b,
                                        const float *old,float *out) {
        const __m256 one=_mm256_set1_ps(1.0f);
        for (int i=0;i<256;i+=8) {
            float reset_sum[8],update_sum[8],reset_exp[8],update_exp[8];
            float candidate_sum[8],candidate[8];
            _mm256_storeu_ps(reset_sum,_mm256_add_ps(_mm256_loadu_ps(b+i),_mm256_loadu_ps(a+i)));
            _mm256_storeu_ps(update_sum,_mm256_add_ps(_mm256_loadu_ps(b+256+i),_mm256_loadu_ps(a+256+i)));
            for (int t=0;t<8;++t) {
                reset_exp[t]=expf(-reset_sum[t]);
                update_exp[t]=expf(-update_sum[t]);
            }
            __m256 reset=_mm256_div_ps(one,_mm256_add_ps(one,_mm256_loadu_ps(reset_exp)));
            __m256 update=_mm256_div_ps(one,_mm256_add_ps(one,_mm256_loadu_ps(update_exp)));
            __m256 product=_mm256_mul_ps(_mm256_loadu_ps(b+512+i),reset);
            _mm256_storeu_ps(candidate_sum,_mm256_add_ps(_mm256_loadu_ps(a+512+i),product));
            for (int t=0;t<8;++t) candidate[t]=tanhf(candidate_sum[t]);
            __m256 value=_mm256_loadu_ps(candidate);
            __m256 difference=_mm256_sub_ps(_mm256_loadu_ps(old+i),value);
            __m256 update_product=_mm256_mul_ps(difference,update);
            _mm256_storeu_ps(out+i,_mm256_add_ps(update_product,value));
        }
    }' 'void dpdf_generated_gru256_exact_avx2(const float *a,const float *b,
                                        const float *old,float *out) {
        for (int i=0;i<256;i+=8) {
            __m256 reset=sigmoid8(_mm256_add_ps(_mm256_loadu_ps(b+i),_mm256_loadu_ps(a+i)));
            __m256 update=sigmoid8(_mm256_add_ps(_mm256_loadu_ps(b+256+i),_mm256_loadu_ps(a+256+i)));
            __m256 candidate=tanh8(_mm256_fmadd_ps(reset,_mm256_loadu_ps(b+512+i),_mm256_loadu_ps(a+512+i)));
            __m256 result=_mm256_fmadd_ps(update,_mm256_sub_ps(_mm256_loadu_ps(old+i),candidate),candidate);
            _mm256_storeu_ps(out+i,result);
        }
    }'
        substituteInPlace src/common/full_ops.c \
          --replace-fail '#if DPDF_MODEL_SIZE == 2' '#if 1'
        echo '#define dpdf_generated_gru256_exact_avx2 dpdfnet8_private_generated_gru256_exact_avx2' >> src/private/namespace8.h
        substituteInPlace CMakeLists.txt \
          --replace-fail 'set_source_files_properties(src/common/avx2.c src/common/int8.c PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma")' \
          'set_source_files_properties(src/common/avx2.c src/common/int8.c src/common/full_ops.c src/common/extended_ops.c src/models/dpdfnet2_48khz_hr/generated_model.c src/models/dpdfnet8_48khz_hr/generated_model.c PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma;-ffp-contract=fast")'
  '';

  meta = {
    description = "DPDFNet optimized W7A8 C runtime (Ceva)";
    homepage = "https://github.com/ceva-ip/DPDFNet";
    license = lib.licenses.asl20;
    platforms = [ "x86_64-linux" ];
  };
})
