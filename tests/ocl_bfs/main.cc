// ocl_bfs — one step (BFS_1) of the breadth-first search of
// vortex/tests/opencl/bfs (Rodinia), with the campaign protocol of fi_harness.h.
//
// The full search needs two launches per level (BFS_1, BFS_2), each with a
// fixed cost of ~30k timestamps in rtlsim: too slow for campaigns. Here the
// host builds a deterministic random graph, runs the search on the CPU up to
// one level (default: the level with the LARGEST frontier, i.e. the most
// divergent step) and launches BFS_1 ONCE from that state.
//
// Output compared (exact, integers): for every (real) node
//   cost[i]                                        (int)
//   mask[i] | updating[i] << 1 | visited[i] << 2   (the three byte flags)
// i.e. 2 * nodes points, in the original node order whatever -s.
//
// Sentinel (-s):
//   0  none: original kernel, work-item i = node i (as before)
//   1  FIXED sentinel, ORIGINAL kernel BFS_1 unchanged. The graph is renumbered
//      so that in every group of W work-items lanes 0..W-2 are real nodes (or
//      padding) and lane W-1 is a private node: always in the frontier, -D
//      edges (default: max degree) to private never-visited targets. It always
//      takes the same path: frontier branch, -D iterations, body every time.
//      With -D = max degree it executes every instruction any lane can execute
//      (all the ifs of BFS_1 have no else), at the price of running every warp
//      for max-degree iterations, even warps with no real frontier node.
//   2  SHADOW sentinel, kernel BFS_1_shadow (kernel_bfs_shadow.cl): same
//      renumbering; the sentinel enters a region only if some real lane of its
//      warp does (warp votes), and writes private target k when it enters the
//      body at iteration k. The expected set of targets is recomputed here by
//      simulating every warp on the graph.
//   3  no sentinel, kernel BFS_1_mchk (kernel_bfs_mchk.cl): BFS_1 with
//      device-only control-flow checks (warp ballot of every condition vs the
//      thread mask inside the branch, mask after every join, per-lane progress:
//      done flags and loop counter). Each lane writes ERR[tid] (0 = ok); a slot
//      never written means the lane stayed off. JSON "sentinel": bad_tmask =
//      lanes with ERR = 1, missing = slots never written, bad_value = others.
//   4  SHADOW sentinel + per-lane HEARTBEAT, kernel BFS_1_shb
//      (kernel_bfs_shb.cl): -s 2 plus ERR[tid] = 0 written by every lane at the
//      end of the kernel. JSON "sentinel": the shadow checks, as -s 2; JSON
//      "heartbeat": {slots, unwritten (lane never reached the end), other (slot
//      overwritten)}; "sentinel_alarm" = either of the two.
//   5  as 4, kernel BFS_1_shm (kernel_bfs_shm.cl): every lane also checks at
//      entry and at the end that the thread mask equals the EXPECTED mask,
//      computed from the indices (not read from the hardware), and writes the
//      result in ERR[tid] (1 = check failed). JSON "heartbeat" adds "flagged".
// Sentinel checks (JSON "sentinel"), per warp: bad_tmask = sentinel frontier
// flag in the wrong state; missing = expected target not written; bad_value =
// target written with a wrong cost, or written when not expected, or the
// sentinel's own cost/visited changed.
//
//   ./ocl_bfs [-n nodes] [-d max_degree] [-l level] [-s 0..5] [-D degree] [-v]

#include "fi_harness.h"

#define KERNEL_NAME "BFS_1"
#define KERNEL_FILE "kernel_bfs.cl"
#define SHADOW_KERNEL_NAME "BFS_1_shadow"
#define SHADOW_KERNEL_FILE "kernel_bfs_shadow.cl"
#define MCHK_KERNEL_NAME "BFS_1_mchk"
#define MCHK_KERNEL_FILE "kernel_bfs_mchk.cl"
#define SHB_KERNEL_NAME "BFS_1_shb"
#define SHB_KERNEL_FILE "kernel_bfs_shb.cl"
#define SHM_KERNEL_NAME "BFS_1_shm"
#define SHM_KERNEL_FILE "kernel_bfs_shm.cl"

typedef struct { int starting; int no_of_edges; } Node;   // same layout as the kernel

cl_device_id device_id = NULL;
cl_context context = NULL;
cl_command_queue commandQueue = NULL;
cl_program program = NULL;
cl_kernel kernel = NULL;
cl_mem nodes_m = NULL, edges_m = NULL, mask_m = NULL, upd_m = NULL, vis_m = NULL, cost_m = NULL, err_m = NULL;
uint8_t* kernel_bin = NULL;

void cleanup() {
  if (commandQueue) { clReleaseCommandQueue(commandQueue); commandQueue = NULL; }
  if (kernel) { clReleaseKernel(kernel); kernel = NULL; }
  if (program) { clReleaseProgram(program); program = NULL; }
  cl_mem* mems[] = {&nodes_m, &edges_m, &mask_m, &upd_m, &vis_m, &cost_m, &err_m};
  for (cl_mem* m : mems) if (*m) { clReleaseMemObject(*m); *m = NULL; }
  if (context) { clReleaseContext(context); context = NULL; }
  if (device_id) { clReleaseDevice(device_id); device_id = NULL; }
  if (kernel_bin) { free(kernel_bin); kernel_bin = NULL; }
}

static int n_nodes = 256;
static int max_deg = 12;
static int level = -1;
static int smode = 0;
static int sdeg = -1;          // -D: degree of the fixed sentinel (default max_deg)
static bool verbose = false;
static const int W = 8;        // hardware threads per warp
static const int R = 16;       // work-items rounded to a multiple of cores * W

static void parse_args(int argc, char** argv) {
  int c;
  while ((c = getopt(argc, argv, "n:d:l:s:D:vh")) != -1) {
    switch (c) {
    case 'n': n_nodes = atoi(optarg); break;
    case 'd': max_deg = atoi(optarg); break;
    case 'l': level = atoi(optarg); break;
    case 's': smode = atoi(optarg); break;
    case 'D': sdeg = atoi(optarg); break;
    case 'v': verbose = true; break;
    default:
      output_crash_json(nullptr, -1, "Invalid command-line arguments");
      exit(-1);
    }
  }
  if (sdeg < 0) sdeg = max_deg;
  if (n_nodes < 2 || max_deg < 1 || smode < 0 || smode > 5 || sdeg < 1 ||
      ((smode == 2 || smode >= 4) && sdeg != max_deg)) {
    output_crash_json(nullptr, -1, "need -n >= 2, -d >= 1, -s 0..5, -D >= 1 (-s 2, 4, 5 use -D = max degree)");
    exit(-1);
  }
}

struct State {
  std::vector<char> mask, upd, vis;
  std::vector<int> cost;
};

// BFS_1 on the CPU (same semantics as the kernel; concurrent writes to the
// same node store the same value, level + 1, so the result is order-free)
static void cpu_bfs1(const std::vector<Node>& nodes, const std::vector<int>& edges, State& s) {
  const int n = nodes.size();
  std::vector<char> frontier = s.mask;
  for (int tid = 0; tid < n; ++tid) {
    if (!frontier[tid]) continue;
    s.mask[tid] = false;
    for (int i = nodes[tid].starting; i < nodes[tid].starting + nodes[tid].no_of_edges; ++i) {
      int id = edges[i];
      if (!s.vis[id]) { s.cost[id] = s.cost[tid] + 1; s.upd[id] = true; }
    }
  }
}

// BFS_2 on the CPU; returns true if a new frontier was produced
static bool cpu_bfs2(State& s) {
  bool over = false;
  for (size_t tid = 0; tid < s.mask.size(); ++tid)
    if (s.upd[tid]) { s.mask[tid] = true; s.vis[tid] = true; s.upd[tid] = false; over = true; }
  return over;
}

static int count(const std::vector<char>& v) { int c = 0; for (char x : v) c += x != 0; return c; }

int main(int argc, char** argv) {
  register_signal_handlers();
  parse_args(argc, argv);

  // ---- graph (private generator: same graph in every run) ----
  const int n = n_nodes;
  auto rnd_int = [](int m) { return (int)(fi_rand01() * m); };   // 0 .. m-1
  std::vector<Node> nodes(n);
  std::vector<int> edges;
  for (int i = 0; i < n; ++i) {
    nodes[i].starting = edges.size();
    nodes[i].no_of_edges = 1 + rnd_int(max_deg);
    for (int e = 0; e < nodes[i].no_of_edges; ++e) edges.push_back(rnd_int(n));
  }

  // ---- CPU search: frontier size of every level ----
  auto initial = [&]() {
    State s;
    s.mask.assign(n, 0); s.upd.assign(n, 0); s.vis.assign(n, 0); s.cost.assign(n, -1);
    s.mask[0] = 1; s.vis[0] = 1; s.cost[0] = 0;               // source: node 0
    return s;
  };
  std::vector<int> frontier_size;
  {
    State s = initial();
    do {
      frontier_size.push_back(count(s.mask));
      cpu_bfs1(nodes, edges, s);
    } while (cpu_bfs2(s));
  }
  if (level < 0) {
    level = 0;
    for (size_t l = 1; l < frontier_size.size(); ++l)
      if (frontier_size[l] > frontier_size[level]) level = l;
  }
  if (level >= (int)frontier_size.size()) {
    output_crash_json(nullptr, -1, "-l beyond the last level of the search");
    exit(-1);
  }
  // state at the start of `level`, and the CPU reference after one BFS_1
  State st = initial();
  for (int l = 0; l < level; ++l) { cpu_bfs1(nodes, edges, st); cpu_bfs2(st); }
  State ref = st;
  cpu_bfs1(nodes, edges, ref);

  // ---- device graph: identity (-s 0) or renumbered with sentinels (-s 1, 2) ----
  // pos[j] = work-item / device node of real node j
  const int rpw = W - 1;
  const bool sgeo = smode == 1 || smode == 2 || smode >= 4; // renumbered graph with sentinel lanes
  const bool shadow = smode == 2 || smode >= 4;              // shadow sentinel kernel
  const bool hb = smode >= 3;                                  // per-lane ERR / heartbeat buffer
  const int warps = sgeo ? (n + rpw - 1) / rpw : 0;
  const int P = sgeo ? ((warps * W + R - 1) / R * R) : n;  // work-items launched
  const int nwarps = sgeo ? P / W : 0;                     // incl. padding warps
  const int Ds = sdeg;                                      // edges of every sentinel
  const int NT = sgeo ? P + nwarps * Ds : n;               // device nodes (+ private targets)
  std::vector<int> pos(n);
  for (int j = 0; j < n; ++j) pos[j] = sgeo ? (j / rpw) * W + j % rpw : j;
  auto sent_id = [](int w) { return w * W + (W - 1); };
  auto target_id = [&](int w, int k) { return P + w * Ds + k; };
  auto sent_cost = [](int w) { return 100 + w; };

  std::vector<Node> dnodes(NT, Node{0, 0});
  std::vector<int> dedges;
  State dst;
  dst.mask.assign(NT, 0); dst.upd.assign(NT, 0); dst.vis.assign(NT, 0); dst.cost.assign(NT, -1);
  for (int j = 0; j < n; ++j) {
    const int p = pos[j];
    dnodes[p].starting = dedges.size();
    dnodes[p].no_of_edges = nodes[j].no_of_edges;
    for (int i = nodes[j].starting; i < nodes[j].starting + nodes[j].no_of_edges; ++i)
      dedges.push_back(pos[edges[i]]);
    dst.mask[p] = st.mask[j]; dst.upd[p] = st.upd[j]; dst.vis[p] = st.vis[j]; dst.cost[p] = st.cost[j];
  }
  if (sgeo) {
    for (int w = 0; w < nwarps; ++w) {
      const int s = sent_id(w);
      dnodes[s].starting = dedges.size();
      dnodes[s].no_of_edges = Ds;
      for (int k = 0; k < Ds; ++k) dedges.push_back(target_id(w, k));
      dst.mask[s] = 1; dst.vis[s] = 1; dst.cost[s] = sent_cost(w);
    }
  }
  if (dedges.empty()) dedges.push_back(0);

  // expected sentinel signature: target written[w][k], frontier flag after
  std::vector<std::vector<char>> exp_written(nwarps, std::vector<char>(Ds, 0));
  std::vector<char> exp_mask(nwarps, 1);
  int warps_frontier = 0, warps_mixed = 0, sum_iters = 0, sum_written = 0;
  for (int w = 0; w < nwarps; ++w) {
    std::vector<int> F;                                   // real frontier nodes of the warp
    for (int l = 0; l < rpw; ++l) {
      const int j = w * rpw + l;
      if (j < n && st.mask[j]) F.push_back(j);
    }
    const int reals = std::max(0, std::min(rpw, n - w * rpw));
    warps_frontier += !F.empty();
    warps_mixed += !F.empty() && (int)F.size() < reals;
    int L = 0;
    for (int j : F) L = std::max(L, nodes[j].no_of_edges);
    if (smode == 1) {                                     // fixed: always the same path
      exp_mask[w] = 0;
      for (int k = 0; k < Ds; ++k) exp_written[w][k] = 1;
    } else if (shadow && !F.empty()) {                    // shadow: what the real lanes do
      exp_mask[w] = 0;
      for (int k = 0; k < L; ++k)
        for (int j : F)
          if (k < nodes[j].no_of_edges && !st.vis[edges[nodes[j].starting + k]]) { exp_written[w][k] = 1; break; }
    }
    sum_iters += L;
    for (int k = 0; k < Ds; ++k) sum_written += exp_written[w][k];
  }

  if (verbose) {
    std::fprintf(stderr, "# nodes %d, edges %zu, levels %zu, launching level %d\n",
                 n, edges.size(), frontier_size.size(), level);
    std::fprintf(stderr, "# frontier per level:");
    for (int f : frontier_size) std::fprintf(stderr, " %d", f);
    std::fprintf(stderr, "\n# frontier at level %d: %d / %d nodes, visited %d\n",
                 level, count(st.mask), n, count(st.vis));
    if (sgeo)
      std::fprintf(stderr, "# sentinel mode %d: work-items %d, warps %d (with frontier %d, mixed %d), "
                   "real loop iterations %d, sentinel targets expected %d of %d\n",
                   smode, P, nwarps, warps_frontier, warps_mixed, sum_iters, sum_written, nwarps * Ds);
  }

  // ---- OpenCL ----
  cl_platform_id platform_id;
  size_t kernel_size;
  CL_CHECK(clGetPlatformIDs(1, &platform_id, NULL));
  CL_CHECK(clGetDeviceIDs(platform_id, CL_DEVICE_TYPE_DEFAULT, 1, &device_id, NULL));
  context = CL_CHECK2(clCreateContext(NULL, 1, &device_id, NULL, NULL, &_err));

  nodes_m = CL_CHECK2(clCreateBuffer(context, CL_MEM_READ_ONLY, NT * sizeof(Node), NULL, &_err));
  edges_m = CL_CHECK2(clCreateBuffer(context, CL_MEM_READ_ONLY, dedges.size() * sizeof(int), NULL, &_err));
  mask_m  = CL_CHECK2(clCreateBuffer(context, CL_MEM_READ_WRITE, NT, NULL, &_err));
  upd_m   = CL_CHECK2(clCreateBuffer(context, CL_MEM_READ_WRITE, NT, NULL, &_err));
  vis_m   = CL_CHECK2(clCreateBuffer(context, CL_MEM_READ_WRITE, NT, NULL, &_err));
  cost_m  = CL_CHECK2(clCreateBuffer(context, CL_MEM_READ_WRITE, NT * sizeof(int), NULL, &_err));

  const char* kfile = smode == 2 ? SHADOW_KERNEL_FILE : smode == 3 ? MCHK_KERNEL_FILE
                    : smode == 4 ? SHB_KERNEL_FILE : smode == 5 ? SHM_KERNEL_FILE : KERNEL_FILE;
  if (0 != read_kernel_file(kfile, &kernel_bin, &kernel_size)) {
    cleanup();
    output_crash_json("read_kernel_file", -1, "Failed to load kernel file");
    exit(-1);
  }
  program = CL_CHECK2(clCreateProgramWithSource(context, 1, (const char**)&kernel_bin, &kernel_size, &_err));
  CL_CHECK(clBuildProgram(program, 1, &device_id, NULL, NULL, NULL));
  kernel = CL_CHECK2(clCreateKernel(program, smode == 2 ? SHADOW_KERNEL_NAME
                                              : smode == 3 ? MCHK_KERNEL_NAME
                                              : smode == 4 ? SHB_KERNEL_NAME
                                              : smode == 5 ? SHM_KERNEL_NAME : KERNEL_NAME, &_err));

  CL_CHECK(clSetKernelArg(kernel, 0, sizeof(cl_mem), &nodes_m));
  CL_CHECK(clSetKernelArg(kernel, 1, sizeof(cl_mem), &edges_m));
  CL_CHECK(clSetKernelArg(kernel, 2, sizeof(cl_mem), &mask_m));
  CL_CHECK(clSetKernelArg(kernel, 3, sizeof(cl_mem), &upd_m));
  CL_CHECK(clSetKernelArg(kernel, 4, sizeof(cl_mem), &vis_m));
  CL_CHECK(clSetKernelArg(kernel, 5, sizeof(cl_mem), &cost_m));
  CL_CHECK(clSetKernelArg(kernel, 6, sizeof(int), &P));
  if (shadow) CL_CHECK(clSetKernelArg(kernel, 7, sizeof(int), &W));
  // -s 3, 4: per-lane error flags / heartbeat, initialised to a value the kernel never writes
  const int32_t ERR_UNWRITTEN = 0x7fc0dead;
  std::vector<int32_t> h_err(hb ? P : 0, ERR_UNWRITTEN);
  if (hb) {
    err_m = CL_CHECK2(clCreateBuffer(context, CL_MEM_READ_WRITE, P * sizeof(int32_t), NULL, &_err));
    CL_CHECK(clSetKernelArg(kernel, smode >= 4 ? 8 : 7, sizeof(cl_mem), &err_m));
  }

  commandQueue = CL_CHECK2(clCreateCommandQueue(context, device_id, 0, &_err));
  CL_CHECK(clEnqueueWriteBuffer(commandQueue, nodes_m, CL_TRUE, 0, NT * sizeof(Node), dnodes.data(), 0, NULL, NULL));
  CL_CHECK(clEnqueueWriteBuffer(commandQueue, edges_m, CL_TRUE, 0, dedges.size() * sizeof(int), dedges.data(), 0, NULL, NULL));
  CL_CHECK(clEnqueueWriteBuffer(commandQueue, mask_m, CL_TRUE, 0, NT, dst.mask.data(), 0, NULL, NULL));
  CL_CHECK(clEnqueueWriteBuffer(commandQueue, upd_m, CL_TRUE, 0, NT, dst.upd.data(), 0, NULL, NULL));
  CL_CHECK(clEnqueueWriteBuffer(commandQueue, vis_m, CL_TRUE, 0, NT, dst.vis.data(), 0, NULL, NULL));
  CL_CHECK(clEnqueueWriteBuffer(commandQueue, cost_m, CL_TRUE, 0, NT * sizeof(int), dst.cost.data(), 0, NULL, NULL));
  if (hb)
    CL_CHECK(clEnqueueWriteBuffer(commandQueue, err_m, CL_TRUE, 0, P * sizeof(int32_t), h_err.data(), 0, NULL, NULL));

  size_t gsz = P, lsz = 1;
  CL_CHECK(clEnqueueNDRangeKernel(commandQueue, kernel, 1, NULL, &gsz, &lsz, 0, NULL, NULL));
  CL_CHECK(clFinish(commandQueue));

  State out;
  out.mask.resize(NT); out.upd.resize(NT); out.vis.resize(NT); out.cost.resize(NT);
  CL_CHECK(clEnqueueReadBuffer(commandQueue, mask_m, CL_TRUE, 0, NT, out.mask.data(), 0, NULL, NULL));
  CL_CHECK(clEnqueueReadBuffer(commandQueue, upd_m, CL_TRUE, 0, NT, out.upd.data(), 0, NULL, NULL));
  CL_CHECK(clEnqueueReadBuffer(commandQueue, vis_m, CL_TRUE, 0, NT, out.vis.data(), 0, NULL, NULL));
  CL_CHECK(clEnqueueReadBuffer(commandQueue, cost_m, CL_TRUE, 0, NT * sizeof(int), out.cost.data(), 0, NULL, NULL));
  if (hb)
    CL_CHECK(clEnqueueReadBuffer(commandQueue, err_m, CL_TRUE, 0, P * sizeof(int32_t), h_err.data(), 0, NULL, NULL));
  cleanup();

  // ---- sentinel checks ----
  std::string extra;
  if (smode == 3) {
    int flagged = 0, unwritten = 0, other = 0;
    for (int32_t e : h_err) {
      if (e == 0) continue;
      if (e == 1) ++flagged; else if (e == ERR_UNWRITTEN) ++unwritten; else ++other;
    }
    const bool alarm = flagged + unwritten + other > 0;
    extra = std::string("  \"sentinel_alarm\": ") + (alarm ? "true" : "false") + ",\n"
          + "  \"sentinel\": {\"mode\": 3, \"degree\": 0, \"slots\": " + std::to_string(P)
          + ", \"bad_value\": " + std::to_string(other) + ", \"missing\": " + std::to_string(unwritten)
          + ", \"bad_tmask\": " + std::to_string(flagged) + "},\n";
  } else if (smode) {
    int bad_value = 0, missing = 0, bad_mask = 0;
    for (int w = 0; w < nwarps; ++w) {
      const int s = sent_id(w);
      if ((out.mask[s] != 0) != (exp_mask[w] != 0)) ++bad_mask;
      if (out.cost[s] != sent_cost(w) || out.vis[s] != 1) ++bad_value;
      for (int k = 0; k < Ds; ++k) {
        const int t = target_id(w, k);
        const bool written = out.upd[t] != 0 || out.cost[t] != -1;
        if (exp_written[w][k]) {
          if (!written) ++missing;
          else if (out.upd[t] != 1 || out.cost[t] != sent_cost(w) + 1 || out.mask[t] != 0 || out.vis[t] != 0) ++bad_value;
        } else if (written || out.mask[t] != 0 || out.vis[t] != 0) {
          ++bad_value;
        }
      }
    }
    bool alarm = bad_value + missing + bad_mask > 0;
    std::string hbj;
    if (smode >= 4) {                                     // heartbeat (+ expected-mask flag, -s 5)
      int unwritten = 0, flagged = 0, other = 0;
      for (int32_t e : h_err) {
        if (e == 0) continue;
        if (e == ERR_UNWRITTEN) ++unwritten; else if (e == 1 && smode == 5) ++flagged; else ++other;
      }
      alarm = alarm || unwritten + flagged + other > 0;
      hbj = "  \"heartbeat\": {\"slots\": " + std::to_string(P) + ", \"unwritten\": " + std::to_string(unwritten)
          + ", \"flagged\": " + std::to_string(flagged) + ", \"other\": " + std::to_string(other) + "},\n";
    }
    extra = std::string("  \"sentinel_alarm\": ") + (alarm ? "true" : "false") + ",\n"
          + "  \"sentinel\": {\"mode\": " + std::to_string(smode) + ", \"degree\": " + std::to_string(Ds)
          + ", \"slots\": " + std::to_string(nwarps) + ", \"bad_value\": " + std::to_string(bad_value)
          + ", \"missing\": " + std::to_string(missing) + ", \"bad_tmask\": " + std::to_string(bad_mask) + "},\n"
          + hbj;
  }

  auto pack = [n](const State& s, const std::vector<int>& at) {
    std::vector<uint32_t> v(2 * n);
    for (int i = 0; i < n; ++i) {
      const int p = at[i];
      v[i] = (uint32_t)s.cost[p];
      v[n + i] = (uint32_t)((s.mask[p] != 0) | (s.upd[p] != 0) << 1 | (s.vis[p] != 0) << 2);
    }
    return v;
  };
  std::vector<int> identity(n);
  for (int i = 0; i < n; ++i) identity[i] = i;
  return fi_report(argc, argv, pack(out, pos), pack(ref, identity), 0, extra);
}
