// kernel_bfs_shm.cl — BFS_1_shadow plus heartbeat plus EXPECTED-MASK check
// (ocl_bfs -s 5). Same as kernel_bfs_shb.cl (-s 4), but each lane also checks,
// at the entry and at the end of the kernel, that the thread mask of its warp
// is the EXPECTED one, computed from the indices (lanes with a valid
// work-item: global id < global size), NOT read from the hardware at entry.
//
// Why: a thread-mask flip switches a lane off for the rest of the work of the
// HARDWARE warp, i.e. also for the following logical warps it runs. A
// reference read at entry (TMASK != m0, -s 3) is already corrupted in those
// warps; a computed reference is not. The surviving lanes see the hole:
//   - at entry:  lane switched off while running an earlier logical warp;
//   - at the end: lane switched off during this logical warp.
// ERR[tid]: 0 = ok, 1 = a mask check failed; a slot never written (host
// initial value) = that lane never reached the end (heartbeat).

#define VOTE_ANY(p) ({ int _r; __asm__ volatile (".insn r 0x0b, 1, 1, %0, %1, x0" : "=r"(_r) : "r"(p)); _r; })
#define TMASK ({ int _v; __asm__ volatile ("csrr %0, 0xCC4" : "=r"(_v)); _v; })

typedef struct{
	int starting;
	int no_of_edges;
} Node;

__kernel void BFS_1_shm(const __global Node* g_graph_nodes,
                        const __global int* g_graph_edges,
                        __global char* g_graph_mask,
                        __global char* g_updating_graph_mask,
                        __global char* g_graph_visited,
                        __global int* g_cost,
                        const int no_of_nodes,
                        const int W,
                        __global int* ERR)
{
  const int tid = get_global_id(0);
  // expected mask: lanes of this warp with a valid work-item
  const int base = tid & ~(W - 1);
  const int valid = (int)get_global_size(0) - base;
  const int expected = valid >= W ? (1 << W) - 1 : (1 << valid) - 1;
  int err = TMASK != expected;                   // entry: lanes lost in an earlier logical warp

  const int sent = (tid & (W - 1)) == (W - 1);
  const int real = sent ^ 1;

  const int inF = (tid < no_of_nodes) & (g_graph_mask[tid] != 0);
  const int goF = VOTE_ANY(inF & real);
  if ((inF & real) | (sent & goF)) {
    g_graph_mask[tid] = false;
    const int start = g_graph_nodes[tid].starting;
    const int deg = g_graph_nodes[tid].no_of_edges;
    for (int k = 0; ; ++k) {
      const int act = k < deg;
      if (!VOTE_ANY(act & real)) break;          // uniform: no real lane has edges left
      if (act) {
        const int id = g_graph_edges[start + k];
        const int unv = g_graph_visited[id] == 0;
        const int goI = VOTE_ANY(unv & real);
        if ((unv & real) | (sent & goI)) {
          g_cost[id] = g_cost[tid] + 1;
          g_updating_graph_mask[id] = true;
        }
      }
    }
  }
  err |= TMASK != expected;                      // end: lanes lost during this logical warp
  ERR[tid] = err;                                // heartbeat + flag
}
