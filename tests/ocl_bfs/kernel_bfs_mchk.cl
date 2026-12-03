// kernel_bfs_mchk.cl — BFS_1 (Rodinia) with DEVICE-ONLY control-flow checks
// (ocl_bfs -s 3), inserted by hand the way a compiler pass would insert them
// at every split / join / divergent loop, without any model of the kernel on
// the host. No sentinel lane: work-item i = node i, as the original.
//
// Two kinds of checks, accumulated in a per-lane error flag ERR[tid]:
//  (a) mask consistency: at every branch, the warp ballot of the condition
//      taken BEFORE the split (who should enter) must equal the thread mask
//      read INSIDE the branch (who did enter); after every join the thread mask
//      must be the one before the split.
//  (b) per-lane progress: a lane switched off inside a region and switched on
//      again by the join / loop-exit mask restore has skipped work, but (a)
//      cannot see it (later ballots are taken without it, the restore hides
//      it). So every lane checks itself after the region: "done" flag set in
//      the branch == its condition, and the loop counter reached the end.
// A lane that stays off until the end never writes ERR[tid]: the host sees the
// slot still at its initial value.
// The "done" flags and the loop counter go through empty volatile asm, so the
// compiler cannot prove the checks always true and delete them.

#define TMASK ({ int _v; __asm__ volatile ("csrr %0, 0xCC4" : "=r"(_v)); _v; })
#define BALLOT(p) ({ int _r; __asm__ volatile (".insn r 0x0b, 3, 1, %0, %1, x0" : "=r"(_r) : "r"(p)); _r; })
#define SET1(x) __asm__ volatile ("li %0, 1" : "=r"(x))
#define OPAQUE(x) __asm__ volatile ("" : "+r"(x))

typedef struct{
	int starting;
	int no_of_edges;
} Node;

__kernel void BFS_1_mchk(const __global Node* g_graph_nodes,
                         const __global int* g_graph_edges,
                         __global char* g_graph_mask,
                         __global char* g_updating_graph_mask,
                         __global char* g_graph_visited,
                         __global int* g_cost,
                         const int no_of_nodes,
                         __global int* ERR)
{
  const int tid = get_global_id(0);
  int err = 0;
  const int m0 = TMASK;                                  // mask at entry

  const int c1 = tid < no_of_nodes;
  const int b1 = BALLOT(c1);
  int d1 = 0;
  if (c1) {
    SET1(d1);
    err |= TMASK != b1;
    const int c2 = g_graph_mask[tid] != 0;
    const int b2 = BALLOT(c2);
    int d2 = 0;
    if (c2) {
      SET1(d2);
      err |= TMASK != b2;
      g_graph_mask[tid] = false;
      const int end = g_graph_nodes[tid].no_of_edges + g_graph_nodes[tid].starting;
      int i = g_graph_nodes[tid].starting;
      for (; i < end; i++) {
        const int id = g_graph_edges[i];
        const int c3 = !g_graph_visited[id];
        const int b3 = BALLOT(c3);
        int d3 = 0;
        if (c3) {
          SET1(d3);
          err |= TMASK != b3;
          g_cost[id] = g_cost[tid] + 1;
          g_updating_graph_mask[id] = true;
        }
        err |= d3 != c3;                                 // progress: inner body
        OPAQUE(i);
      }
      err |= i != end;                                   // progress: all my edges
    }
    err |= d2 != c2;                                     // progress: frontier body
    err |= TMASK != b1;                                  // join restored the mask
  }
  err |= d1 != c1;
  err |= TMASK != m0;                                    // back to the entry mask
  ERR[tid] = err;
}
