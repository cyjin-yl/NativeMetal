// SPDX-License-Identifier: MIT
// Offline code generation only: this test never submits PM4 or opens a GPU.
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/mtlb_parser.hpp"
#include "cleanroom_sibling_mtlb_fixture.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
void require(bool value, const std::string &message) {
    if (!value) throw std::runtime_error(message);
}

struct Compiler {
    NmAirCompiler *ptr = nullptr;
    explicit Compiler(uint32_t chip) {
        require(nm_air_compiler_create(chip, &ptr) == NM_AIR_OK && ptr,
                "compiler creation failed for chip " + std::to_string(chip));
        require(nm_air_compiler_has_mesa_backend(ptr) != 0,
                "Mesa backend is required; a stub is not a passing test");
    }
    ~Compiler() { nm_air_compiler_destroy(ptr); }
    Compiler(const Compiler &) = delete;
    Compiler &operator=(const Compiler &) = delete;
};

struct Shader {
    NmAirCompiledShader value{};
    ~Shader() { nm_air_shader_free(&value); }
    Shader() = default;
    Shader(const Shader &) = delete;
    Shader &operator=(const Shader &) = delete;
};

std::vector<uint8_t> read_file(const fs::path &path) {
    std::ifstream f(path, std::ios::binary);
    require(bool(f), "cannot read " + path.string());
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

void write_file(const fs::path &path, const void *data, size_t size) {
    std::ofstream f(path, std::ios::binary);
    require(bool(f), "cannot write " + path.string());
    f.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
    require(bool(f), "short write " + path.string());
}

std::vector<uint8_t> binary(const Shader &shader) {
    return {shader.value.ir3_bytes, shader.value.ir3_bytes + shader.value.ir3_byte_count};
}

void compile(Compiler &compiler, const NmAirCompileRequest &request, Shader &shader) {
    const auto status = nm_air_compile(compiler.ptr, &request, &shader.value);
    require(status == NM_AIR_OK,
            std::string(request.function_name) + ": status=" + std::to_string(status) + " " +
                (shader.value.error_detail_utf8 ? shader.value.error_detail_utf8 : ""));
    require(shader.value.ir3_bytes && shader.value.ir3_byte_count > 0,
            "successful compile did not emit IR3");
    require(shader.value.ir3_byte_count == shader.value.reflection.binary_bytes,
            "IR3/reflection byte length mismatch");
    if (shader.value.reflection.chip_id == NM_AIR_CHIP_ADRENO_650) {
        const auto &r = shader.value.reflection;
        require(r.full_reg_footprint <= 64 && r.shared_size_bytes <= 32u * 1024u,
                "A650 code generation exceeded native register/shared-memory limits");
        if (r.stage == NM_AIR_STAGE_COMPUTE) {
            require(r.constlen_vec4s <= 256, "A650 used Gen7-sized compute constants");
        }
    }
    uint8_t digest[32]{};
    nm::air::sha256_bytes(shader.value.ir3_bytes, shader.value.ir3_byte_count, digest);
    require(std::memcmp(digest, shader.value.reflection.binary_sha256, sizeof(digest)) == 0,
            "reflection binary SHA-256 mismatch");
}

void save_shader(const fs::path &dir, const std::string &stem, const Shader &shader) {
    const auto &s = shader.value;
    const auto &r = s.reflection;
    write_file(dir / (stem + ".ir3.bin"), s.ir3_bytes, s.ir3_byte_count);
    const char *dis = s.disasm_utf8 ? s.disasm_utf8 : "";
    const char *nir = s.nir_utf8 ? s.nir_utf8 : "";
    write_file(dir / (stem + ".compiler-disasm.txt"), dis, std::strlen(dis));
    write_file(dir / (stem + ".nir.txt"), nir, std::strlen(nir));
    std::ofstream f(dir / (stem + ".reflection.json"));
    require(bool(f), "cannot write reflection");
    f << "{\n  \"scope\": \"offline-codegen\",\n"
      << "  \"chip_id\": " << r.chip_id << ",\n"
      << "  \"stage\": " << r.stage << ",\n"
      << "  \"binary_bytes\": " << r.binary_bytes << ",\n"
      << "  \"binding_count\": " << r.binding_count << ",\n"
      << "  \"input_count\": " << r.input_count << ",\n"
      << "  \"output_count\": " << r.output_count << ",\n"
      << "  \"full_reg_footprint\": " << r.full_reg_footprint << ",\n"
      << "  \"constlen_vec4s\": " << r.constlen_vec4s << ",\n"
      << "  \"shared_size_bytes\": " << r.shared_size_bytes << ",\n"
      << "  \"subgroup_size\": " << r.subgroup_size << ",\n"
      << "  \"local_size\": [" << r.local_size[0] << ", " << r.local_size[1]
      << ", " << r.local_size[2] << "],\n"
      << "  \"flags\": " << r.flags << ",\n"
      << "  \"cs_local_id_regid\": " << r.cs_local_id_regid << ",\n"
      << "  \"cs_wgid_constid\": " << r.cs_wgid_constid << "\n}\n";
}

void test_cache(Compiler &a650, Compiler &a740, const NmAirCompileRequest &debug_request,
                const fs::path &cache) {
    NmAirCompileRequest request = debug_request;
    request.flags &= ~(NM_AIR_FLAG_CAPTURE_DISASM | NM_AIR_FLAG_CAPTURE_NIR);
    NmAirCacheKey key650{}, key740{};
    require(nm_air_cache_compute_key(NM_AIR_CHIP_ADRENO_650, &request, &key650) == NM_AIR_OK &&
                nm_air_cache_compute_key(NM_AIR_CHIP_ADRENO_740, &request, &key740) == NM_AIR_OK,
            "cache key generation failed");
    require(std::strcmp(key650.hex, key740.hex) != 0, "cross-chip cache keys collided");
    fs::create_directories(cache);
    const std::string path = cache.string();
    Shader first, hit650, wrong_chip, absent740, first740, hit740;
    int hit = -1;
    require(nm_air_compile_cached(a650.ptr, path.c_str(), &request, &first.value, &hit) == NM_AIR_OK &&
                hit == 0, "A650 first cache compile was not a miss");
    require(nm_air_compile_cached(a650.ptr, path.c_str(), &request, &hit650.value, &hit) == NM_AIR_OK &&
                hit == 1, "A650 second cache compile was not a hit");
    require(binary(first) == binary(hit650) &&
                hit650.value.reflection.chip_id == NM_AIR_CHIP_ADRENO_650,
            "A650 cached artifact/reflection changed");
    require(nm_air_cache_load(path.c_str(), NM_AIR_CHIP_ADRENO_740, &key650,
                              &wrong_chip.value) == NM_AIR_CACHE_ERR_MISMATCH,
            "A650 cache header was accepted for A740");
    require(nm_air_cache_load(path.c_str(), NM_AIR_CHIP_ADRENO_740, &key740,
                              &absent740.value) == NM_AIR_CACHE_MISS,
            "A650 entry incorrectly populated A740 cache");
    require(nm_air_compile_cached(a740.ptr, path.c_str(), &request, &first740.value, &hit) == NM_AIR_OK &&
                hit == 0, "A740 first cache compile was not a miss");
    require(nm_air_compile_cached(a740.ptr, path.c_str(), &request, &hit740.value, &hit) == NM_AIR_OK &&
                hit == 1, "A740 second cache compile was not a hit");
    require(binary(first740) == binary(hit740) &&
                hit740.value.reflection.chip_id == NM_AIR_CHIP_ADRENO_740,
            "A740 cached artifact/reflection changed");
    std::puts("[PASS] distinct A650/A740 entries, exact cache hits, cross-chip header rejection");
}
} // namespace

int main(int argc, char **argv) {
    try {
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        require(argc == 3, "usage: test_a650_offline <a650_compute.bc> <fresh-output-dir>");
        const fs::path output = argv[2];
        fs::create_directories(output);
        const auto bc = read_file(argv[1]);
        require(!bc.empty(), "empty AIR bitcode fixture");
        using namespace nm_test_fixture;
        const auto mtlb = build_synthetic_mtlb({
            {"a650_compute", 2, bc.data(), bc.size(), true},
            {"a650_half_fma", 2, bc.data(), bc.size(), true},
            {"a650_subgroup", 2, bc.data(), bc.size(), true},
        });
        write_file(output / "a650_compute.metallib", mtlb.data(), mtlb.size());

        Compiler a650(NM_AIR_CHIP_ADRENO_650), a740(NM_AIR_CHIP_ADRENO_740);
        NmAirCompileRequest request{};
        request.metallib_bytes = mtlb.data();
        request.metallib_size = mtlb.size();
        request.function_name = "a650_compute";
        request.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS |
                        NM_AIR_FLAG_VERIFY_MTLB_SHA | NM_AIR_FLAG_CAPTURE_DISASM |
                        NM_AIR_FLAG_CAPTURE_NIR;
        request.local_size_override[0] = 64;
        request.local_size_override[1] = request.local_size_override[2] = 1;

        Shader cs650, cs740, fp16;
        compile(a650, request, cs650);
        compile(a740, request, cs740);
        for (const auto *s : {&cs650, &cs740}) {
            const auto &r = s->value.reflection;
            require(r.stage == NM_AIR_STAGE_COMPUTE && r.binding_count == 1,
                    "integer kernel lost compute stage or buffer binding");
            require(r.local_size[0] == 64 && r.local_size[1] == 1 && r.local_size[2] == 1,
                    "workgroup size reflection mismatch");
            require(r.cs_local_id_regid != NM_AIR_INVALID_REGID &&
                        r.cs_wgid_constid != NM_AIR_INVALID_REGID,
                    "thread-position sysval reflection missing");
            require(s->value.disasm_utf8 && std::strstr(s->value.disasm_utf8, "stib"),
                    "integer kernel lost its observable buffer store");
        }
        require(cs650.value.reflection.chip_id == NM_AIR_CHIP_ADRENO_650 &&
                    cs740.value.reflection.chip_id == NM_AIR_CHIP_ADRENO_740,
                "wrong compiled target identity");
        // This dependent integer sequence has different native Gen6/Gen7
        // scheduling delays at the Mesa pin. A relabeled A740 result must fail.
        require(binary(cs650) != binary(cs740),
                "A650 target emitted the unchanged A740 instruction stream");
        save_shader(output, "a650_compute", cs650);
        save_shader(output, "a740_compute", cs740);
        std::puts("[PASS] SHA-checked synthetic MTLB -> integer compute IR3 + sysval/buffer reflection");

        request.function_name = "a650_half_fma";
        compile(a650, request, fp16);
        require(fp16.value.reflection.binding_count == 2 &&
                    (fp16.value.reflection.flags & NM_AIR_REFL_USES_FP16) != 0,
                "FP16 kernel lost buffer bindings or half precision");
        require(fp16.value.disasm_utf8 && std::strstr(fp16.value.disasm_utf8, "mad.f16"),
                "A650 FP16 fma was not preserved as native mad.f16");
        require(std::strstr(fp16.value.disasm_utf8, "mad.f32") == nullptr,
                "A650 FP16 test unexpectedly promoted to FP32");
        save_shader(output, "a650_half_fma", fp16);
        std::puts("[PASS] native A650 FP16 FMA and two-buffer reflection");

        request.function_name = "a650_subgroup";
        Shader subgroup;
        compile(a650, request, subgroup);
        require(subgroup.value.reflection.subgroup_size == 64 &&
                    (subgroup.value.reflection.flags & NM_AIR_REFL_USES_SUBGROUPS) != 0 &&
                    subgroup.value.disasm_utf8 &&
                    std::strstr(subgroup.value.disasm_utf8, "shfl.xor"),
                "A650 subgroup shuffle or 64-lane reflection missing");
        save_shader(output, "a650_subgroup", subgroup);
        std::puts("[PASS] A650 subgroup shuffle and wave-size reflection");

        const auto fragment = build_synthetic_mtlb({
            {"fragment_main", 1, kBcCallerVisRef, sizeof(kBcCallerVisRef), true},
            {"ColorConvert_f32", 4, kBcSiblingV1, sizeof(kBcSiblingV1), true},
            {"ScaleAlpha", 4, kBcTransitiveHelper, sizeof(kBcTransitiveHelper), true},
        });
        NmAirCompileRequest fs_request{};
        fs_request.metallib_bytes = fragment.data();
        fs_request.metallib_size = fragment.size();
        fs_request.function_name = "fragment_main";
        fs_request.flags = request.flags;
        Shader fs650;
        compile(a650, fs_request, fs650);
        require(fs650.value.reflection.stage == NM_AIR_STAGE_FRAGMENT &&
                    fs650.value.reflection.output_count > 0 &&
                    fs650.value.disasm_utf8 && std::strstr(fs650.value.disasm_utf8, "mad.f32"),
                "A650 fragment lost linked arithmetic or output reflection");
        save_shader(output, "a650_fragment", fs650);
        std::puts("[PASS] A650 fragment MTLB with linked visible functions");

        const auto unsupported = build_synthetic_mtlb({
            {"a650_unsupported", 2, bc.data(), bc.size(), true},
        });
        NmAirCompileRequest bad_request = request;
        bad_request.metallib_bytes = unsupported.data();
        bad_request.metallib_size = unsupported.size();
        bad_request.function_name = "a650_unsupported";
        Shader rejected;
        require(nm_air_compile(a650.ptr, &bad_request, &rejected.value) ==
                    NM_AIR_ERR_UNSUPPORTED_INTRINSIC &&
                    rejected.value.error_detail_utf8 && !rejected.value.ir3_bytes,
                "unsupported AIR intrinsic did not fail explicitly");

        auto corrupt = mtlb;
        nm::air::MtlbArchive parsed;
        std::string parse_error;
        require(nm::air::parse_mtlb(mtlb.data(), mtlb.size(), true, parsed, parse_error),
                "test fixture is not a valid SHA-checked MTLB: " + parse_error);
        const auto *selected = parsed.find_function("a650_compute");
        require(selected && selected->bitcode_ptr && selected->bitcode_size > 0,
                "selected entry has no bitcode to corrupt");
        // nm_air_compile verifies the selected entry, so damage that entry's
        // payload rather than an unrelated sibling at the end of the archive.
        const size_t payload_offset = static_cast<size_t>(selected->bitcode_ptr - mtlb.data());
        corrupt[payload_offset + selected->bitcode_size - 1] ^= 1;
        bad_request = request;
        bad_request.metallib_bytes = corrupt.data();
        bad_request.function_name = "a650_compute";
        Shader corrupt_shader;
        require(nm_air_compile(a650.ptr, &bad_request, &corrupt_shader.value) ==
                    NM_AIR_ERR_INVALID_MTLB && !corrupt_shader.value.ir3_bytes,
                "corrupt MTLB hash was accepted");

        NmAirReflection vs{};
        vs.chip_id = NM_AIR_CHIP_ADRENO_650;
        vs.stage = NM_AIR_STAGE_VERTEX;
        NmAirVsFsLinkage link{};
        require(nm_air_link_vs_fs(&vs, &fs650.value.reflection, &link) ==
                    NM_AIR_ERR_UNSUPPORTED_CHIP,
                "A650 incorrectly entered the A7xx VPC linker");
        std::puts("[PASS] unsupported AIR, corrupt MTLB, and unimplemented A650 fixed-function linkage rejected");

        request.function_name = "a650_compute";
        test_cache(a650, a740, request, output / "cache");
        std::puts("[PASS] A650 offline compiler suite; GPU execution was not tested");
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[FAIL] %s\n", e.what());
        return 1;
    }
}
