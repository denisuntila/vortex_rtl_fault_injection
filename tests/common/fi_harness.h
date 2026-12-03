// fi_harness.h — campaign protocol shared by the ocl_<kernel> hosts.
//
// Every host prints exactly one top-level JSON object with "status" (the
// format parsed by tests/ocl_test/run_experiment.py, same as ocl_test):
//   {"status": "masked_error" | "sdc", "total_points", "divergent_count",
//    "divergent_data": [{"index_value", "actual_v", "expected_v", "hamming_dist"}],
//    "reference": "golden" | "cpu" | "golden_written", "golden_file"}
//   {"status": "crash", "crash": {"signal", "message", "message_size"}}
//
// Reference for the comparison:
//   * golden file (default): the output of a fault-free rtlsim run, compared
//     BIT FOR BIT. File name: golden_<binary>_<args>.bin in the working dir.
//   * FI_WRITE_GOLDEN=1: writes the golden file. The output is first checked
//     against the CPU reference (with the kernel's tolerance); if it does not
//     match, nothing is written and the run reports a crash.
//     Run it WITHOUT injection: FAULT_TIMESTAMP=100000000000000 FAULT_BIT_INDEX=0
//   * no golden file: falls back to the CPU reference with tolerance
//     ("reference": "cpu"), like the original Vortex tests.
//
// Each host must define `void cleanup()` (releases its OpenCL objects).

#pragma once

#include <CL/opencl.h>
#include <unistd.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <vector>

void cleanup();

inline void output_crash_json(const char* expr, int code, const char* details) {
  const char* msg = details ? details : "Runtime execution error";
  std::cout << "{\n";
  std::cout << "  \"status\": \"crash\",\n";
  std::cout << "  \"crash\": {\n";
  std::cout << "    \"signal\": \"" << (expr ? expr : "SIG_UNKNOWN") << " (code " << code << ")\",\n";
  std::cout << "    \"message\": \"" << msg << "\",\n";
  std::cout << "    \"message_size\": " << std::strlen(msg) << "\n";
  std::cout << "  }\n";
  std::cout << "}\n";
}

inline void fi_signal_handler(int sig) {
  cleanup();
  output_crash_json(nullptr, sig, strsignal(sig));
  _exit(sig);
}

inline void register_signal_handlers() {
  struct sigaction sa;
  sa.sa_handler = fi_signal_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGSEGV, &sa, NULL);
  sigaction(SIGABRT, &sa, NULL);
  sigaction(SIGFPE,  &sa, NULL);
  sigaction(SIGILL,  &sa, NULL);
  sigaction(SIGBUS,  &sa, NULL);
}

#define CL_CHECK(_expr)                                                     \
   do {                                                                     \
     cl_int _err = _expr;                                                   \
     if (_err == CL_SUCCESS)                                                \
       break;                                                               \
     cleanup();                                                             \
     output_crash_json(#_expr, _err, "OpenCL API call failed");             \
     exit(-1);                                                              \
   } while (false)

#define CL_CHECK2(_expr)                                                    \
   ({                                                                       \
     cl_int _err = CL_INVALID_VALUE;                                        \
     decltype(_expr) _ret = _expr;                                          \
     if (_err != CL_SUCCESS) {                                              \
       cleanup();                                                           \
       output_crash_json(#_expr, _err, "OpenCL API call failed");           \
       exit(-1);                                                            \
     }                                                                      \
     _ret;                                                                  \
   })

inline int read_kernel_file(const char* filename, uint8_t** data, size_t* size) {
  if (!filename || !data || !size) return -1;
  FILE* fp = fopen(filename, "r");
  if (!fp) return -1;
  fseek(fp, 0, SEEK_END);
  long fsize = ftell(fp);
  rewind(fp);
  *data = (uint8_t*)malloc(fsize);
  *size = fread(*data, 1, fsize, fp);
  fclose(fp);
  return 0;
}

// Private generator for the input data. NOT std::rand(): pocl builds the
// kernel through LLVM, and libLLVMSupport reseeds the global srand() with
// time and pid (unique temp file names), so data drawn with rand() after
// clBuildProgram changes from run to run whatever srand(seed) came before.
// Uniform in [0, 1) with 24 random bits (exact in float).
inline float fi_rand01() {
  static std::mt19937 gen(50);
  return (float)(gen() >> 8) * (1.0f / 16777216.0f);
}

inline uint32_t fi_bits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
inline uint32_t fi_bits(int32_t i) { return static_cast<uint32_t>(i); }

template <typename T>
std::vector<uint32_t> fi_to_bits(const std::vector<T>& v) {
  std::vector<uint32_t> out(v.size());
  for (size_t i = 0; i < v.size(); ++i) out[i] = fi_bits(v[i]);
  return out;
}

// golden_<binary>_<args>.bin, non-alphanumeric characters replaced by '_'
inline std::string fi_golden_path(int argc, char** argv) {
  std::string name = argv[0];
  size_t slash = name.find_last_of('/');
  if (slash != std::string::npos) name = name.substr(slash + 1);
  for (int i = 1; i < argc; ++i) { name += "_"; name += argv[i]; }
  for (char& c : name)
    if (!isalnum(static_cast<unsigned char>(c))) c = '_';
  return "golden_" + name + ".bin";
}

// Distance in ULP between two floats given as bit patterns (same sign assumed
// close; different signs are far apart unless both are +-0).
inline bool fi_close(uint32_t a, uint32_t b, uint32_t max_ulp) {
  if (a == b) return true;
  if (max_ulp == 0) return false;
  int64_t ia = (a & 0x80000000u) ? -(int64_t)(a & 0x7fffffffu) : (int64_t)a;
  int64_t ib = (b & 0x80000000u) ? -(int64_t)(b & 0x7fffffffu) : (int64_t)b;
  int64_t d = ia - ib;
  return (d < 0 ? -d : d) <= (int64_t)max_ulp;
}

// Compares `out` with the reference, prints the JSON, returns the exit code.
// `cpu_ulp`: tolerance (in ULP) against the CPU reference; 0 = exact.
// `extra_json`: optional extra top-level fields, printed as given after
// "golden_file" (each line `  "key": value,\n`), e.g. the sentinel checks.
inline int fi_report(int argc, char** argv,
                     const std::vector<uint32_t>& out,
                     const std::vector<uint32_t>& cpu_ref,
                     uint32_t cpu_ulp,
                     const std::string& extra_json = "") {
  const std::string gpath = fi_golden_path(argc, argv);
  const char* wenv = std::getenv("FI_WRITE_GOLDEN");
  const bool write_golden = wenv && std::strcmp(wenv, "0") != 0;

  std::vector<uint32_t> expected;
  std::string reference;
  uint32_t tol = 0;

  if (write_golden) {
    size_t bad = 0;
    for (size_t i = 0; i < out.size(); ++i)
      if (!fi_close(out[i], cpu_ref[i], cpu_ulp)) ++bad;
    if (bad) {
      std::string msg = "golden run differs from the CPU reference in " +
                        std::to_string(bad) + " elements: golden not written";
      output_crash_json("FI_WRITE_GOLDEN", -1, msg.c_str());
      return 2;
    }
    FILE* fp = fopen(gpath.c_str(), "wb");
    if (!fp || fwrite(out.data(), 4, out.size(), fp) != out.size()) {
      if (fp) fclose(fp);
      output_crash_json("FI_WRITE_GOLDEN", -1, "cannot write the golden file");
      return 2;
    }
    fclose(fp);
    expected = out;
    reference = "golden_written";
  } else {
    FILE* fp = fopen(gpath.c_str(), "rb");
    if (fp) {
      fseek(fp, 0, SEEK_END);
      long gsize = ftell(fp);
      rewind(fp);
      if (gsize != (long)(out.size() * 4)) {
        fclose(fp);
        output_crash_json("golden", -1, "golden file size does not match the output size");
        return 2;
      }
      expected.resize(out.size());
      size_t got = fread(expected.data(), 4, out.size(), fp);
      fclose(fp);
      if (got != out.size()) {
        output_crash_json("golden", -1, "cannot read the golden file");
        return 2;
      }
      reference = "golden";
    } else {
      expected = cpu_ref;
      tol = cpu_ulp;
      reference = "cpu";
    }
  }

  struct Div { uint32_t index, actual, expected; int hd; };
  std::vector<Div> divs;
  for (size_t i = 0; i < out.size(); ++i)
    if (!fi_close(out[i], expected[i], tol))
      divs.push_back({(uint32_t)i, out[i], expected[i], __builtin_popcount(out[i] ^ expected[i])});

  const bool passed = divs.empty();
  std::cout << "{\n";
  std::cout << "  \"status\": \"" << (passed ? "masked_error" : "sdc") << "\",\n";
  std::cout << "  \"reference\": \"" << reference << "\",\n";
  std::cout << "  \"golden_file\": \"" << gpath << "\",\n";
  std::cout << extra_json;
  std::cout << "  \"total_points\": " << out.size() << ",\n";
  std::cout << "  \"divergent_count\": " << divs.size() << ",\n";
  std::cout << "  \"divergent_data\": [\n";
  for (size_t i = 0; i < divs.size(); ++i) {
    char a[11], e[11];
    std::snprintf(a, sizeof(a), "0x%08x", divs[i].actual);
    std::snprintf(e, sizeof(e), "0x%08x", divs[i].expected);
    std::cout << "    {\"index_value\": " << divs[i].index
              << ", \"actual_v\": \"" << a << "\", \"expected_v\": \"" << e
              << "\", \"hamming_dist\": " << divs[i].hd << "}"
              << (i + 1 < divs.size() ? "," : "") << "\n";
  }
  std::cout << "  ]\n";
  std::cout << "}\n";
  return passed ? 0 : 1;
}
