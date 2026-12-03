// kernel_bfs_shadow.cl — BFS_1 (Rodinia) with a SHADOW sentinel lane per warp
// (ocl_bfs -s 2). For the real lanes it computes exactly what BFS_1 computes.
//
// Work-item p is node p (the host renumbers the graph): in every group of W
// work-items, lanes 0..W-2 are real nodes (or padding), lane W-1 is the
// sentinel, a private node whose edges point to private, never visited nodes.
//
// The sentinel enters every region that at least one REAL lane of its warp
// enters, decided by warp votes (active lanes only):
//   - the frontier branch:   if some real lane is in the frontier
//   - the edge loop:          the loop runs while some real lane still has edges
//                             (uniform exit, the sentinel has max_degree edges)
//   - the "not visited" body: at iteration k, if some real lane enters it
// Every time it enters the body it writes its private target k: the set of
// targets written is a signature of the control flow of the warp, which the
// host recomputes from the graph (never from the votes of the same run).
// Conditions are combined with bitwise operators (no short-circuit), so that
// each region is one divergent branch shared by real lanes and sentinel.

#define VOTE_ANY(p) ({ int _r; __asm__ volatile (".insn r 0x0b, 1, 1, %0, %1, x0" : "=r"(_r) : "r"(p)); _r; })

typedef struct{
	int starting;
	int no_of_edges;
} Node;

__kernel void BFS_1_shadow(const __global Node* g_graph_nodes,
                           const __global int* g_graph_edges,
                           __global char* g_graph_mask,
                           __global char* g_updating_graph_mask,
                           __global char* g_graph_visited,
                           __global int* g_cost,
                           const int no_of_nodes,
                           const int W)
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
}
