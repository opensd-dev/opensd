//! \file calculate_work.cpp
//! \brief MPI rank allocation and circuit partitioning.
//!
//! **Model decomposition.** MPI ranks are first distributed among the flow
//! circuits and heat slabs according to workload. By default, a solid node
//! has the same weight as a fluid node. `OPENSD_SOLID_NODE_WEIGHT` adjusts
//! the solid-node weight. Larger flow circuits can receive more ranks, while
//! smaller components may share a rank. Each flow circuit gets a dedicated
//! communicator via `MPI_Comm_split`.
//!
//! **Circuit decomposition.** Only flow circuits assigned more than one rank
//! are partitioned using METIS. Each heat slab remains on one rank to preserve
//! its complete solid-energy system, including axial conduction.
#include "opensd/simulation.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <numeric>
#include <string>
#include <unordered_map>
#include <vector>

#include <metis.h>
#include <petscksp.h>
// Load pybind11 before the circuit headers pull in CoolProp's thread_local macro.
#include <pybind11/pybind11.h>

#include "opensd/circuit.h"
#include "opensd/error.h"
#include "opensd/hslab.h"
#include "opensd/message_passing.h"
#include "opensd/settings.h"

namespace opensd {

struct Allocation {
  std::vector<int> ranks_for_c;  // number of ranks assigned to each component
  std::vector<int> start;        // first rank assigned to each component
};

//! Allocate rank ranges in proportion to the estimated component work.
//! If components outnumber ranks, assign each component to the least-loaded
//! rank in descending order of estimated work.
Allocation allocate_circuits(int P, const std::vector<long long>& work) {
  int C = (int)work.size();
  Allocation alloc;
  alloc.ranks_for_c.assign(C, 0);
  alloc.start.assign(C, 0);

  // -----------------------------------
  // Case 1: Enough ranks (C <= P)
  // -----------------------------------
  if (C <= P) {
    long double total = 0.0L;
    for (auto w : work) total += (long double)std::max(1LL, w);

    // initial floor
    for (int i = 0; i < C; ++i) {
      long double exact = (long double)P * ((long double)std::max(1LL, work[i]) / total);
      int k = (int)std::floor(exact);
      alloc.ranks_for_c[i] = std::max(1, k);
    }

    // fix sum with largest remainders
    int sum = 0; for (int k : alloc.ranks_for_c) sum += k;
    struct R { int i; long double frac; };
    std::vector<R> rem; rem.reserve(C);

    for (int i = 0; i < C; ++i) {
      long double exact = (long double)P * ((long double)std::max(1LL, work[i]) / total);
      rem.push_back({i, exact - (long double)std::floor(exact)});
    }

    if (sum < P) {
      std::sort(rem.begin(), rem.end(), [](auto& a, auto& b){ return a.frac > b.frac; });
      for (int t = 0; t < P - sum; ++t)
        alloc.ranks_for_c[rem[t % C].i] += 1;
    } else if (sum > P) {
      std::sort(rem.begin(), rem.end(), [](auto& a, auto& b){ return a.frac < b.frac; });
      int excess = sum - P;
      while (excess > 0) {
        for (const auto& r : rem) {
          if (alloc.ranks_for_c[r.i] > 1) {
            --alloc.ranks_for_c[r.i];
            --excess;
            if (excess == 0) break;
          }
        }
      }
    }

    // prefix sums -> [lo,hi) ranges
    for (int i = 1; i < C; ++i)
      alloc.start[i] = alloc.start[i-1] + alloc.ranks_for_c[i-1];
  }

  // -----------------------------------
  // Case 2: Not enough ranks (C > P)
  // -----------------------------------
  else {
    struct Bin { long long load = 0; std::vector<int> circuits; };
    std::vector<Bin> bins(P);

    // Sort circuits by descending work
    std::vector<int> order(C);
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(),
              [&](int a, int b){ return work[a] > work[b]; });

    for (int ci : order) {
      // pick bin with least load
      auto it = std::min_element(bins.begin(), bins.end(),
                                 [](auto& x, auto& y){ return x.load < y.load; });
      it->circuits.push_back(ci);
      it->load += work[ci];
    }

    // each circuit gets exactly 1 rank, possibly shared
    for (int r = 0; r < P; ++r) {
      for (int ci : bins[r].circuits) {
        alloc.ranks_for_c[ci] = 1;
        alloc.start[ci] = r;   // directly assign rank id
      }
    }
  }

  return alloc;
}

namespace {

Allocation allocate_component_ranks()
{
  // Index flow circuits first, then HSLABs. Use one unit of work per fluid
  // node and OPENSD_SOLID_NODE_WEIGHT units per solid node (default 1).
  std::vector<long long> work;
  work.reserve(model::circuits.size() + model::hslabs.size());
  for (auto& c : model::circuits) {
    work.push_back(static_cast<long long>(c->nodes.size()));
  }

  double solid_node_weight = 1.0;
  if (const char* value = std::getenv("OPENSD_SOLID_NODE_WEIGHT")) {
    solid_node_weight = std::max(0.01, std::atof(value));
  }
  for (auto& hslab : model::hslabs) {
    long long solid_nodes = 0;
    for (auto& layer : hslab->layers) {
      solid_nodes += static_cast<long long>(layer->snodes.size());
    }
    work.push_back(std::max(1LL, static_cast<long long>(
        std::llround(solid_node_weight * solid_nodes))));
  }

  Allocation alloc = allocate_circuits(mpi::n_procs, work);
  auto& ranks_for_c = alloc.ranks_for_c;
  auto& start       = alloc.start;

  // Keep each HSLAB's complete solid-energy system on one rank, including axial
  // conduction. Redistribute any excess HSLAB ranks among the flow circuits.
  int excess_ranks = 0;
  for (size_t hidx = 0; hidx < model::hslabs.size(); ++hidx) {
    const size_t aidx = model::circuits.size() + hidx;
    if (ranks_for_c[aidx] > 1) {
      excess_ranks += ranks_for_c[aidx] - 1;
      ranks_for_c[aidx] = 1;
    }
  }
  if (excess_ranks > 0 && !model::circuits.empty()) {
    while (excess_ranks-- > 0) {
      size_t best = 0;
      for (size_t i = 1; i < model::circuits.size(); ++i) {
        if (work[i] * ranks_for_c[best] > work[best] * ranks_for_c[i]) best = i;
      }
      ++ranks_for_c[best];
    }
    start[0] = 0;
    for (size_t i = 1; i < start.size(); ++i)
      start[i] = start[i - 1] + ranks_for_c[i - 1];
  }
  return alloc;
}

void assign_circuits_to_ranks(const Allocation& alloc)
{
  for (size_t cidx = 0; cidx < model::circuits.size(); ++cidx) {
    auto& circuit = model::circuits[cidx];

    int world_rank = mpi::rank; // 0..P-1
    int color = MPI_UNDEFINED;
    int key   = 0;

    int lo = alloc.start[cidx];
    int hi = alloc.start[cidx] + alloc.ranks_for_c[cidx];
    if (world_rank >= lo && world_rank < hi) {
      color = (int)cidx;                  // one color per circuit
      key   = world_rank - lo;         // rank inside that circuit
    }

    MPI_Comm circuit_comm = MPI_COMM_NULL;
    MPI_Comm_split(mpi::intracomm, color, key, &circuit_comm);

    if (settings::verbosity >= 6) {
      std::cout << "Rank " << world_rank
                << " checking circuit " << circuit->identifier
                << " lo=" << lo << " hi=" << hi
                << " color=" << color << " key=" << key
                << std::endl;
    }

    // if this process is NOT part of this circuit, skip it entirely
    if (circuit_comm == MPI_COMM_NULL) {
      // Remember to set these so other code knows this process doesn't participate.
      circuit->comm = MPI_COMM_NULL;
      continue;
    }

    // store communicator and local rank/size
    circuit->comm = circuit_comm;
    int cir_rank=-1, cir_size=-1;
    MPI_Comm_rank(circuit_comm, &cir_rank);
    MPI_Comm_size(circuit_comm, &cir_size);
    circuit->rank_in_comm = cir_rank;
    circuit->comm_size    = cir_size;

    if (settings::verbosity >= 6) {
      std::cout << "Global rank " << mpi::rank
                << " -> Circuit " << circuit->identifier
                << " | circuit rank: " << circuit->rank_in_comm
                << " / " << (circuit->comm_size - 1)
                << " (comm_size=" << circuit->comm_size << ")"
                << std::endl;
    }
    model::circuits_owned.push_back(circuit);
  }
}

void assign_hslabs_to_ranks(const Allocation& alloc)
{
  for (size_t hidx = 0; hidx < model::hslabs.size(); ++hidx) {
    auto& hslab = model::hslabs[hidx];
    const size_t aidx = model::circuits.size() + hidx;
    const int lo = alloc.start[aidx];
    const int hi = lo + alloc.ranks_for_c[aidx];
    const int color = mpi::rank >= lo && mpi::rank < hi
                        ? static_cast<int>(aidx) : MPI_UNDEFINED;
    MPI_Comm_split(mpi::intracomm, color, mpi::rank - lo, &hslab->comm);
    hslab->root_world_rank = lo;
    if (hslab->comm != MPI_COMM_NULL) {
      MPI_Comm_rank(hslab->comm, &hslab->rank_in_comm);
      MPI_Comm_size(hslab->comm, &hslab->comm_size);
      model::hslabs_owned.push_back(hslab);
    } else {
      hslab->rank_in_comm = -1;
      hslab->comm_size = 0;
    }
  }
}

using VertexMap = std::unordered_map<std::shared_ptr<Node>, idx_t>;

std::vector<idx_t> partition_circuit_nodes(const std::shared_ptr<Circuit>& circuit,
                                           VertexMap& node_to_vertex)
{
  const int cir_size = circuit->comm_size;
  idx_t vertex_count = 0;
  for (auto& node : circuit->nodes) {
    node_to_vertex[node] = vertex_count++;
  }

  // Adjacency graph (CSR format)
  std::vector<idx_t> xadj(vertex_count + 1, 0);

  for (auto& face : circuit->faces) {
    idx_t u = node_to_vertex[face->unode];
    idx_t v = node_to_vertex[face->dnode];
    xadj[u + 1]++;
    xadj[v + 1]++;
  }

  // Convert xadj to cumulative sum
  for (size_t i = 1; i < xadj.size(); ++i) {
    xadj[i] += xadj[i - 1];
  }

  std::vector<idx_t> adjncy(xadj.back());
  std::vector<idx_t> current = xadj;  // track where to insert next neighbor

  for (auto& face : circuit->faces) {
    idx_t u = node_to_vertex[face->unode];
    idx_t v = node_to_vertex[face->dnode];

    adjncy[current[u]++] = v;
    adjncy[current[v]++] = u;
  }

  idx_t nvtxs = vertex_count;
  idx_t ncon = 1;
  idx_t nparts = cir_size;  // Set this to number of partitions
  std::vector<idx_t> part(vertex_count);  // Output

  idx_t objval;
  if (nparts > 1) {
    idx_t options[METIS_NOPTIONS];
    METIS_SetDefaultOptions(options);
    options[METIS_OPTION_CONTIG] = 1;

    int status = METIS_PartGraphKway(&nvtxs, &ncon,
                                     xadj.data(), adjncy.data(),
                                     NULL, NULL, NULL,
                                     &nparts, NULL, NULL, options,
                                     &objval, part.data());

    if (status != METIS_OK) {
        fatal_error("METIS partitioning failed");
    }
  } else {
    // Assign everything to part 0
    std::fill(part.begin(), part.end(), 0);
  }
  return part;
}

PetscInt reindex_nodes_by_rank(const std::shared_ptr<Circuit>& circuit, size_t cidx,
                               const std::vector<idx_t>& part)
{
  const int cir_rank = circuit->rank_in_comm;
  const int cir_size = circuit->comm_size;
  MPI_Comm circuit_comm = circuit->comm;
  const idx_t nvtxs = part.size();
  std::vector<PetscInt> counts(cir_size, 0);
  for (PetscInt i = 0; i < nvtxs; ++i) {
    counts[part[i]]++;
  }

  // Compute the first PETSc node index owned by each circuit rank.
  std::vector<PetscInt> offsets(cir_size, 0);
  for (int r = 1; r < cir_size; ++r) {
    offsets[r] = offsets[r-1] + counts[r-1];
  }
  // Map between model node indices and PETSc indices grouped by owning rank.
  circuit->old2new.resize(nvtxs);
  circuit->new2old.resize(nvtxs);
  std::vector<PetscInt> position = offsets; // running positions
  for (PetscInt i = 0; i < nvtxs; ++i) {
    PetscInt r = part[i];
    circuit->old2new[i] = position[r]++;
    circuit->new2old[circuit->old2new[i]] = i;
  }

  std::ofstream fout("partition_c" + std::to_string(cidx) + "_rank_" + std::to_string(cir_rank) + ".txt");
  for (int i = 0; i < nvtxs; ++i) {
      fout << circuit->nodes[i]->identifier
         << " old=" << i
         << " part=" << part[i]
         << " petsc=" << circuit->old2new[i] << "\n";

  }
  fout.close();

  MPI_Barrier(circuit_comm);
  if (cir_rank == 0) {
      if (settings::verbosity >= 6)
        std::cerr << "METIS partition debug print complete.\n";
  }
  return counts[cir_rank];
}

void assign_node_and_face_ownership(const std::shared_ptr<Circuit>& circuit, size_t cidx,
                              const std::vector<idx_t>& part,
                              VertexMap& node_to_vertex)
{
  const int cir_rank = circuit->rank_in_comm;
  size_t i = 0;
  circuit->faces_owned.clear();
  circuit->face_indices_owned.clear();
  circuit->ghost_faces_owned.clear();
  circuit->ghost_face_indices_owned.clear();
  circuit->ghost_nodes_owned.clear();
  circuit->ghost_nodes_owned1.clear();
  circuit->ghost_indices_owned.clear();

  for (auto& face : circuit->faces) {
    int u_rank = part[node_to_vertex[face->unode]];
    int v_rank = part[node_to_vertex[face->dnode]];
    face->owner = u_rank;
    if (face->owner == cir_rank) {
      circuit->faces_owned.push_back(face);
      circuit->face_indices_owned.push_back(i);
    }

    if ((u_rank == cir_rank || v_rank == cir_rank) && face->owner != cir_rank) {
      circuit->ghost_faces_owned[face->owner].push_back(face);
      circuit->ghost_face_indices_owned.push_back(i);
    }

    if (v_rank != cir_rank && u_rank == cir_rank) {
      circuit->ghost_nodes_owned[v_rank].push_back(face->dnode);
      circuit->ghost_nodes_owned1.push_back(face->dnode);
      circuit->ghost_indices_owned.push_back(circuit->old2new[face->dnode->node_ind]);
    }
    if (u_rank != cir_rank && v_rank == cir_rank) {
      circuit->ghost_nodes_owned[u_rank].push_back(face->unode);
      circuit->ghost_nodes_owned1.push_back(face->unode);
      circuit->ghost_indices_owned.push_back(circuit->old2new[face->unode->node_ind]);
    }
    ++i;
  }

  std::ofstream ghost_debug("ghosts_circuit" + std::to_string(cidx) + "_rank_" + std::to_string(cir_rank) + ".txt");
  for (const auto& [rank, nodes] : circuit->ghost_nodes_owned) {
    ghost_debug << "Need nodes from rank " << rank << ": ";
    for (auto node : nodes)
      ghost_debug << node->identifier << " ";
    ghost_debug << "\n";
  }
  for (const auto& [rank, faces] : circuit->ghost_faces_owned) {
    ghost_debug << "Need faces from rank " << rank << ": ";
    for (auto face : faces)
      ghost_debug << face->faceno << " ";

    ghost_debug << "\n";
  }
  ghost_debug.close();

  for (auto& node : circuit->nodes) {
    if (part[node_to_vertex[node]] == cir_rank) {
      circuit->nodes_owned.push_back(node);
      circuit->indices_owned.push_back(circuit->old2new[node->node_ind]);
    }
  }

  // Debug print faces_owned per rank
  {
    std::ofstream fout("faces_owned_c" + std::to_string(cidx) + "_rank_" + std::to_string(cir_rank)+ ".txt");

    fout << "Rank " << mpi::rank << " owns " << circuit->faces_owned.size() << " faces\n";
    for (auto& face : circuit->faces_owned) {
      fout << "Face " << face->faceno
           << " upstream node: " << face->unode->identifier
           << " (rank " << part[node_to_vertex[face->unode]] << ")"
           << " downstream node: " << face->dnode->identifier
           << " (rank " << part[node_to_vertex[face->dnode]] << ")"
           << " => Owner: " << face->owner << "\n";
    }
  }
}

void reindex_faces_by_rank(const std::shared_ptr<Circuit>& circuit, size_t cidx)
{
  const int cir_rank = circuit->rank_in_comm;
  const int cir_size = circuit->comm_size;
  // 1) Count faces per rank
  std::vector<PetscInt> face_counts(cir_size, 0);
  for (size_t f = 0; f < circuit->faces.size(); ++f) {
    int owner = circuit->faces[f]->owner;  // set earlier as u_rank
    if (owner >= 0 && owner < cir_size) face_counts[owner]++;
  }

  // 2) Offsets per rank
  std::vector<PetscInt> face_offsets(cir_size, 0);
  for (int r = 1; r < cir_size; ++r) {
    face_offsets[r] = face_offsets[r-1] + face_counts[r-1];
  }

  // 3) Map old face index -> new contiguous index
  circuit->face_old2new.assign(circuit->faces.size(), -1);
  std::vector<PetscInt> face_position = face_offsets; // running insertion points

  for (size_t f = 0; f < circuit->faces.size(); ++f) {
    int owner = circuit->faces[f]->owner;
    if (owner >= 0 && owner < cir_size) {
      circuit->face_old2new[f] = face_position[owner]++;
    }
  }

  // Debug dump
  {
    std::ofstream fdbg("face_reindex_c" + std::to_string(cidx) +
                       "_rank_" + std::to_string(cir_rank) + ".txt");
    fdbg << "Rank " << cir_rank << ": face_counts/offsets\n";
    for (int r = 0; r < cir_size; ++r) {
      fdbg << "  r=" << r << " count=" << face_counts[r]
           << " off=" << face_offsets[r] << "\n";
    }
    fdbg << "\nold -> new (by owner):\n";
    for (size_t f = 0; f < circuit->faces.size(); ++f) {
      const auto& face = circuit->faces[f];
      fdbg << "  face_old=" << f
           << " faceno=" << face->faceno
           << " owner=" << face->owner
           << " new=" << circuit->face_old2new[f] << "\n";
    }
  }
}

void initialize_petsc_system(const std::shared_ptr<Circuit>& circuit,
                             PetscInt local_nrows, PetscInt global_nrows)
{
  MPI_Comm circuit_comm = circuit->comm;
  auto &A = circuit->A;
  MatCreate(circuit_comm, &A);
  MatSetSizes(A, local_nrows, local_nrows, global_nrows, global_nrows);
  MatSetFromOptions(A);
  MatSetUp(A);

  auto &Ah = circuit->Ah;
  MatCreate(circuit_comm, &Ah);
  MatSetSizes(Ah, local_nrows, local_nrows, global_nrows, global_nrows);
  MatSetFromOptions(Ah);
  MatSetUp(Ah);

  auto &b = circuit->b;
  VecCreate(circuit_comm, &b);
  VecSetSizes(b, local_nrows, global_nrows);
  VecSetFromOptions(b);

  auto &bh = circuit->bh;
  VecCreate(circuit_comm, &bh);
  VecSetSizes(bh, local_nrows, global_nrows);
  VecSetFromOptions(bh);

  auto &pc = circuit->pc;
  VecCreate(circuit_comm, &pc);
  VecSetSizes(pc, local_nrows, global_nrows);
  VecSetFromOptions(pc);

  auto &enth = circuit->enth;
  VecCreate(circuit_comm, &enth);
  VecSetSizes(enth, local_nrows, global_nrows);
  VecSetFromOptions(enth);

  auto &ksp = circuit->ksp;
  KSPCreate(circuit->comm, &ksp);
  KSPSetOperators(ksp, A, A);
  KSPSetFromOptions(ksp);

  auto &ksph = circuit->ksph;
  KSPCreate(circuit->comm, &ksph);
  KSPSetOperators(ksph, Ah, Ah);
  KSPSetFromOptions(ksph);
}

void create_ghost_vectors(const std::shared_ptr<Circuit>& circuit)
{
  MPI_Comm circuit_comm = circuit->comm;
  PetscInt n_faces_owned = circuit->face_indices_owned.size();
  // ghost indices in PETSc global numbering
  circuit->ghost_face_global_indices.clear();
  for (auto f_old : circuit->ghost_face_indices_owned) {
    circuit->ghost_face_global_indices.push_back(circuit->face_old2new[f_old]);
  }
  PetscInt n_faces_ghost = circuit->ghost_face_global_indices.size();

  // Create ghost vectors
  VecCreateGhost(circuit_comm, n_faces_owned, PETSC_DECIDE, n_faces_ghost,
                 circuit->ghost_face_global_indices.data(), &circuit->vflow_gues_local);
  VecCreateGhost(circuit_comm, n_faces_owned, PETSC_DECIDE, n_faces_ghost,
                 circuit->ghost_face_global_indices.data(), &circuit->aminus_local);
  VecCreateGhost(circuit_comm, n_faces_owned, PETSC_DECIDE, n_faces_ghost,
                 circuit->ghost_face_global_indices.data(), &circuit->aplus_local);
  VecCreateGhost(circuit_comm, n_faces_owned, PETSC_DECIDE, n_faces_ghost,
                 circuit->ghost_face_global_indices.data(), &circuit->bplus_local);
  VecCreateGhost(circuit_comm, n_faces_owned, PETSC_DECIDE, n_faces_ghost,
                 circuit->ghost_face_global_indices.data(), &circuit->bminus_local);

  VecCreateGhost(circuit_comm, n_faces_owned, PETSC_DECIDE, n_faces_ghost,
                 circuit->ghost_face_global_indices.data(), &circuit->rhomass_local);

  PetscInt n_local = circuit->indices_owned.size();
  PetscInt nghost  = circuit->ghost_indices_owned.size();

  VecCreateGhost(circuit_comm, n_local, PETSC_DECIDE, nghost,
                 circuit->ghost_indices_owned.data(), &circuit->pc_local);

  VecCreateGhost(circuit_comm, n_local, PETSC_DECIDE, nghost,
                 circuit->ghost_indices_owned.data(), &circuit->velocity_local);

  VecCreateGhost(circuit_comm, n_local, PETSC_DECIDE, nghost,
                 circuit->ghost_indices_owned.data(), &circuit->enth_local);
}

void initialize_circuit_partition(const std::shared_ptr<Circuit>& circuit, size_t cidx)
{
  VertexMap node_to_vertex;
  const auto part = partition_circuit_nodes(circuit, node_to_vertex);
  const auto local_nrows = reindex_nodes_by_rank(circuit, cidx, part);
  assign_node_and_face_ownership(circuit, cidx, part, node_to_vertex);
  reindex_faces_by_rank(circuit, cidx);
  initialize_petsc_system(circuit, local_nrows, part.size());
  create_ghost_vectors(circuit);
}

} // namespace

//! Assign ranks to flow circuits and HSLABs, then partition multi-rank
//! flow circuits and initialize their PETSc matrices and ghost vectors.
void calculate_work()
{
  const auto alloc = allocate_component_ranks();
  model::circuits_owned.clear();
  model::hslabs_owned.clear();
  assign_circuits_to_ranks(alloc);
  assign_hslabs_to_ranks(alloc);

  for (size_t cidx = 0; cidx < model::circuits.size(); ++cidx) {
    auto& circuit = model::circuits[cidx];
    if (circuit->comm != MPI_COMM_NULL) {
      initialize_circuit_partition(circuit, cidx);
    }
  }
}

} // namespace opensd
