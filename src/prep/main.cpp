// acvd-prep: local preparation of the player's own PS3 game inputs (adapted from the AC4 port's ac4-prep).
//   acvd-prep cpu                        (exit code 3 if the CPU lacks x86-64-v3 features)
//   acvd-prep check  --disc <disc> --files <decrypted-files-dir> [--pup <PS3UPDAT.PUP>]
//                                        (every input verified by SHA-256; exit code 4 lists every problem)
//   acvd-prep check-disc --disc <disc>   (the disc folder alone: BLUS31194 01.00, EBOOT.BIN by SHA-256)
//   acvd-prep import --disc <disc> --files <decrypted-files-dir> --data <install\local>
//                                        (eboot.elf, relocated lle/*.elf, dev_flash files, disc_root.txt)
//   acvd-prep spu-records --manifest <acvd_spu_manifest.txt> --out <spu_cache-dir> <prepared-dir>
//                                        (SPU code records rebuilt from the player's prepared files)
//   acvd-prep settings --file <settings.ini>   (tester defaults when the file does not exist)
//   acvd-prep report --install <install> --out <zip>   (the feedback report; prints what is in it)
// Inputs are only read; every write is checked against the protected roots.
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include "common/known_inputs.h"
#include "prep/formats.h"

using namespace ac4;
using namespace ac4::prep;

namespace {

std::string arg_value(int& i, int argc, char** argv) {
  if (i + 1 >= argc) throw std::runtime_error(std::string("missing value after ") + argv[i]);
  return argv[++i];
}

int cpu_check() {  // the generated code and runtime are built for x86-64-v3 (CMakeLists AC4_CPU_FLAGS)
  __builtin_cpu_init();
  const char* need[] = {"avx", "avx2", "fma", "bmi", "bmi2", "sse4.2", "popcnt"};
  bool has[] = {__builtin_cpu_supports("avx"),  __builtin_cpu_supports("avx2"),   __builtin_cpu_supports("fma"),
                __builtin_cpu_supports("bmi"),  __builtin_cpu_supports("bmi2"),   __builtin_cpu_supports("sse4.2"),
                __builtin_cpu_supports("popcnt")};
  std::string missing;
  for (size_t i = 0; i < sizeof need / sizeof *need; ++i)
    if (!has[i]) missing += std::string(missing.empty() ? "" : ", ") + need[i];
  if (!missing.empty()) {
    std::printf("this CPU lacks %s: the port needs an x86-64-v3 CPU (AVX2, FMA3, BMI2; Intel Haswell 2013 or AMD Zen or newer)\n",
                missing.c_str());
    return 3;
  }
  std::printf("CPU supports x86-64-v3 (AVX2, FMA3, BMI1/2)\n");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc < 2) {
      std::fprintf(stderr, "usage: acvd-prep cpu|check|import|spu-records|settings|report ... (see source header)\n");
      return 2;
    }
    std::string cmd = argv[1];
    std::string out, manifest, disc, files, data, pup, file, install;
    std::vector<std::string> pos;
    for (int i = 2; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--out") out = arg_value(i, argc, argv);
      else if (a == "--manifest") manifest = arg_value(i, argc, argv);
      else if (a == "--disc") disc = arg_value(i, argc, argv);
      else if (a == "--files") files = arg_value(i, argc, argv);
      else if (a == "--data") data = arg_value(i, argc, argv);
      else if (a == "--pup") pup = arg_value(i, argc, argv);
      else if (a == "--file") file = arg_value(i, argc, argv);
      else if (a == "--install") install = arg_value(i, argc, argv);
      else pos.push_back(a);
    }
    if (cmd == "cpu") return cpu_check();
    if (cmd == "check" && !disc.empty()) {
      if (!pup.empty()) {
        std::error_code ec;
        if (!fs::is_regular_file(pup, ec)) throw std::runtime_error("firmware file not found: " + pup);
        std::string h = crypto::sha256_file_hex(pup);
        if (h == inputs::kPup493.sha256)
          std::printf("firmware: PS3UPDAT.PUP is system software 4.93 (known file)\n");
        else
          std::printf("firmware: PS3UPDAT.PUP is not the known 4.93 file (sha256 %s); fine if the decrypted modules below match\n",
                      h.c_str());
      }
      Found f = find_inputs(disc, files);
      std::string problems = check_inputs(disc, f, false);
      if (!problems.empty()) {
        std::printf("these inputs are missing or not the expected files:\n%s", problems.c_str());
        return 4;
      }
      std::printf("all inputs match: BLUS31194 01.00 disc, EBOOT.elf, %d system modules of %s, flashATRAC.pic, flashMP3.pic\n",
                  inputs::kModuleCount, inputs::kSystemSoftware);
      return 0;
    }
    if (cmd == "check-disc" && !disc.empty()) {  // the disc alone (before anything is decrypted)
      check_disc(disc);
      std::printf("disc: %s %s, disc version %s (EBOOT.BIN checked)\n", inputs::kTitleName, inputs::kTitleId, inputs::kDiscVersion);
      return 0;
    }
    if (cmd == "import" && !disc.empty() && !data.empty()) {
      Found f = find_inputs(disc, files);
      std::fputs(import_inputs(disc, f, data).c_str(), stdout);
      return 0;
    }
    if (cmd == "spu-records" && !manifest.empty() && !out.empty() && pos.size() == 1) {
      SpuRecordStats st = rebuild_spu_records(manifest, pos[0], out);
      std::fputs(st.notes.c_str(), stdout);
      std::printf("SPU code records from %s: %zu written, %zu unchanged, %zu skipped; %zu rebuilt in part\n", manifest.c_str(), st.written,
                  st.unchanged, st.skipped, st.partial);
      return st.notes.empty() ? 0 : 5;
    }
    if (cmd == "settings" && !file.empty()) {
      std::printf("%s\n", write_default_settings(file).c_str());
      return 0;
    }
    if (cmd == "report" && !install.empty() && !out.empty()) {
      std::fputs(make_report(install, out).c_str(), stdout);
      std::printf("report written: %s\n", out.c_str());
      return 0;
    }
    std::fprintf(stderr, "bad arguments for '%s'\n", cmd.c_str());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
