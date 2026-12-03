// kernel_bfs_shb.cl — BFS_1_shadow (kernel_bfs_shadow.cl) plus a per-lane
// HEARTBEAT (ocl_bfs -s 4). Identical to the shadow kernel except for the last
// line: every lane (real, padding and sentinel) writes ERR[tid] = 0 after the
// whole kernel. The host initialises ERR to a value the kernel never writes, so
// a slot still holding it means that lane never reached the end (e.g. switched
// off by a thread-mask flip and never switched on again); any other non-zero
// value means a store landed at a wrong address.
// The shadow sentinel checks (value / signature) are unchanged.

#define VOTE_ANY(p) ({ int _r; __asm__ volatile (".insn r 0x0b, 1, 1, %0, %1, x0" : "=r"(_r) : "r"(p)); _r; })

typedef struct{
	int starting;
	int no_of_edges;
} Node;

__kernel void BFS_1_shb(const __global Node* g_graph_nodes,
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
  ERR[tid] = 0;                                  // heartbeat: this lane reached the end
}
