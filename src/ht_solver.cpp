//! \file ht_solver.cpp
//! \brief Solid heat conduction and thermal coupling to fluid circuits.
//!
//! Solve complete HSLABs serially and apply wall heat rates to fluid faces.
#include "opensd/ht_solver.h"

#include <Eigen/Dense>   // For matrix manipulations
#include <Eigen/Sparse>
#include <Eigen/SparseCholesky>
#include <Eigen/SparseLU>
#include <cstdlib>
#include <memory>
#include <unordered_map>
#include "opensd/simulation.h"
#include "opensd/timer.h"

#include "opensd/hslab.h"
#include "opensd/circuit.h"
#include "opensd/settings.h"

namespace opensd {

  namespace solid {

namespace {

void update_solid_properties(HSlab& slab) {
  for (auto& layer : slab.layers) {
    for (auto& snode : layer->snodes) {
      snode->ther_gues->update(snode->temp_gues);
      snode->heat_input = snode->heat_frac * layer->heat_input;
    }
    for (auto& iface : layer->ifaces) {
      iface->ther_gues->update();
      iface->update_temp();
    }
    for (auto& jface : layer->jfaces) {
      jface->ther_gues->update();
      jface->update_temp();
    }
  }
}

void update_hslab_coupling(HSlab& slab) {
  update_solid_properties(slab);
  auto apply = [&](const auto& nodes, const auto& kind, const auto& value,
                   const auto& faces) {
    double total = 0.0;
    for (size_t i = 0; i < nodes.size(); ++i) {
      const double rate = exec_ht(kind, value, faces, nodes[i]->Ai, nodes[i], i);
      nodes[i]->heat_transfer = rate;
      total += rate;
      if (kind == "pipe") faces[i]->heat_hslab.push_back(rate);
    }
    return total;
  };
  slab.uheat_transfer = apply(slab.uwnodes, slab.uvar, slab.uval, slab.uval1);
  slab.dheat_transfer = apply(slab.dwnodes, slab.dvar, slab.dval, slab.dval1);
}

} // namespace

/// Solve each complete slab, including axial conduction, in model order.
void exec_energy(double time, double delt, bool trans_sim, double alpha_heat,
                 int main_iter) {
  simulation::time_solid_energy.start();
  // Several walls can contribute to the same face. Clear it once per solve.
  for (auto& circuit : model::circuits) {
    for (auto& pipe : circuit->pipes) {
      for (auto& face : pipe->faces) face->heat_hslab.clear();
    }
    for (auto& node : circuit->nodes) node->heat_hslab.clear();
  }
  for (auto& hslab : model::hslabs) {
    int n = 0;
    for (auto &layer : hslab->layers) n += layer->nnodes;
    n *= hslab->ninc;
    if (n <= 0) continue;

    Eigen::VectorXd tempVec = Eigen::VectorXd::Zero(n);
    int i = -1;
    {
      simulation::time_hslab_assembly.start();
      // Compute one coefficient per wall node before assembly. A Python
      // batch callback must return results in the same order as the faces.
      auto pipe_htc = [](const std::string& bvar, const Input& bval,
                         const vector<std::shared_ptr<Face>>& faces,
                         const vector<std::shared_ptr<SNode>>& wall_nodes) {
        std::vector<double> values;
        if (bvar != "pipe") return values;
        values.resize(wall_nodes.size());
        if (bval.type == InputType::CONSTANT) {
          std::fill(values.begin(), values.end(), bval.constant_value);
        } else {
          py::gil_scoped_acquire gil;
          if (py::hasattr(bval.py_callable, "batch")) {
            py::list density, velocity, diameter, cpmass, conductivity;
            for (const auto& face : faces) {
              density.append(face->ther_gues->rhomass());
              velocity.append(face->velocity);
              const auto* pface = dynamic_cast<const PFace*>(face.get());
              if (!pface) {
                throw std::runtime_error("Batch pipe heat-transfer function requires pipe faces.");
              }
              diameter.append(pface->diameter);
              cpmass.append(face->ther_gues->cpmass());
              conductivity.append(face->ther_gues->conductivity());
            }
            py::sequence result = bval.py_callable.attr("batch")(
              density, velocity, diameter, cpmass, conductivity);
            if (py::len(result) != static_cast<py::ssize_t>(values.size())) {
              throw std::runtime_error("Batch heat-transfer function returned the wrong number of values.");
            }
            for (size_t j = 0; j < values.size(); ++j) {
              values[j] = result[j].cast<double>();
            }
          } else {
            for (size_t j = 0; j < wall_nodes.size(); ++j) {
              values[j] = bval.py_callable(faces[j], wall_nodes[j].get()).cast<double>();
            }
          }
        }
        return values;
      };
      const auto uhtc = pipe_htc(hslab->uvar, hslab->uval,
                                 hslab->uval1, hslab->uwnodes);
      const auto dhtc = pipe_htc(hslab->dvar, hslab->dval,
                                 hslab->dval1, hslab->dwnodes);
      // Cache the five-point stencil, rebuilding its values on every solve.
      // East/west neighbors are ninc entries apart. North/south neighbors
      // are adjacent within each group of ninc and cannot wrap across groups.
      struct MatrixCache {
        int ninc = 0;
        Eigen::SparseMatrix<double> matrix;
      };
      static std::unordered_map<const HSlab*, MatrixCache> matrix_cache;
      auto& cached_matrix = matrix_cache[hslab.get()];
      auto& A = cached_matrix.matrix;
      if (A.rows() != n || cached_matrix.ninc != hslab->ninc) {
        std::vector<Eigen::Triplet<double>> pattern;
        pattern.reserve(5 * n);
        for (int row = 0; row < n; ++row) {
          pattern.emplace_back(row, row, 1.0);
          if (row >= hslab->ninc)
            pattern.emplace_back(row, row - hslab->ninc, 1.0);
          if (row + hslab->ninc < n)
            pattern.emplace_back(row, row + hslab->ninc, 1.0);
          if (row % hslab->ninc != 0)
            pattern.emplace_back(row, row - 1, 1.0);
          if ((row + 1) % hslab->ninc != 0)
            pattern.emplace_back(row, row + 1, 1.0);
        }
        A.resize(n, n);
        A.setFromTriplets(pattern.begin(), pattern.end());
        A.makeCompressed();
        cached_matrix.ninc = hslab->ninc;
      }
      std::fill(A.valuePtr(), A.valuePtr() + A.nonZeros(), 0.0);
      Eigen::VectorXd b = Eigen::VectorXd::Zero(n);

      for (auto &layer : hslab->layers) {
        for (auto &node : layer->snodes) {
          ++i;
          // For each face, split conductance between the implicit matrix
          // (+G on the diagonal, -G at the neighbor) and the old heat
          // inflow on the right-hand side.
          double diagonal = 0.0;
        if (node->eface != nullptr) {
          double aE  = alpha_heat * node->eface->A * node->eface->ther_gues->conductivity() / node->eface->delx;
          double aE0 = (1.0 - alpha_heat) * node->eface->A * node->eface->ther_old->conductivity() / node->eface->delx;
          b(i) -= (node->temp_old - node->eface->dnode->temp_old) * aE0;
          int col = i + hslab->ninc;
          if (col >= 0 && col < n) A.coeffRef(i, col) = -aE;
          diagonal += aE;
        }
  
        if (node->wface != nullptr) {
          double aW  = alpha_heat * node->wface->A * node->wface->ther_gues->conductivity() / node->wface->delx;
          double aW0 = (1.0 - alpha_heat) * node->wface->A * node->wface->ther_old->conductivity() / node->wface->delx;
          b(i) -= (node->temp_old - node->wface->unode->temp_old) * aW0;
          int col = i - hslab->ninc;
          if (col >= 0 && col < n) A.coeffRef(i, col) = -aW;
          diagonal += aW;
        }
  
        if (node->nface != nullptr) {
          double aN  = alpha_heat * node->nface->A * node->nface->ther_gues->conductivity() / layer->dely;
          double aN0 = (1.0 - alpha_heat) * node->nface->A * node->nface->ther_old->conductivity() / layer->dely;
          b(i) -= (node->temp_old - node->nface->dnode->temp_old) * aN0;
          int col = i + 1;
          if (col >= 0 && col < n) A.coeffRef(i, col) = -aN;
          diagonal += aN;
        }
  
        if (node->sface != nullptr) {
          double aS  = alpha_heat * node->sface->A * node->sface->ther_gues->conductivity() / layer->dely;
          double aS0 = (1.0 - alpha_heat) * node->sface->A * node->sface->ther_old->conductivity() / layer->dely;
          b(i) -= (node->temp_old - node->sface->unode->temp_old) * aS0;
          int col = i - 1;
          if (col >= 0 && col < n) A.coeffRef(i, col) = -aS;
          diagonal += aS;
        }

        b(i) = b(i) + alpha_heat * node->heat_input + (1.0 - alpha_heat) * node->heat_input_old;
        // Storage uses the old heat capacity on the right-hand side
        // and the current estimate on the diagonal.
        if (trans_sim) {
          b(i) = b(i) + node->ther_old->cpmass() * node->ther_old->rhomass() * node->vol / delt * node->temp_old;
          diagonal += node->ther_gues->cpmass() * node->ther_gues->rhomass() * node->vol / delt;
        }
  
        // The stored heat rate is positive outward, so subtract its
        // old-time contribution from the energy entering the solid.
        if (node->u_boundary_index >= 0) {
          const int bc_index = node->u_boundary_index;
          const double* htc = uhtc.empty() ? nullptr : &uhtc[bc_index];
          auto [Ainc, binc] = exec_bc(hslab->uvar, hslab->uval, hslab->uval1, node->Ai, node, bc_index, htc);
          b(i) = b(i) + alpha_heat * binc - (1.0 - alpha_heat) * node->heat_transfer_old;
          diagonal += alpha_heat * Ainc;
        }

        if (node->d_boundary_index >= 0) {
          const int bc_index = node->d_boundary_index;
          const double* htc = dhtc.empty() ? nullptr : &dhtc[bc_index];
          auto [Ainc, binc] = exec_bc(hslab->dvar, hslab->dval, hslab->dval1, node->Ai, node, bc_index, htc);
          b(i) = b(i) + alpha_heat * binc - (1.0 - alpha_heat) * node->heat_transfer_old;
          diagonal += alpha_heat * Ainc;
        }
        A.coeffRef(i, i) = diagonal;
        }
      } // end building A, b
      simulation::time_hslab_assembly.stop();

      simulation::time_hslab_solve.start();
      using LDLT = Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>>;
      // Reuse symbolic analysis but refactor the current coefficients.
      // If factorization fails, try sparse LU and finally dense QR.
      struct LDLTCache {
        int rows = 0;
        Eigen::Index nonzeros = 0;
        std::unique_ptr<LDLT> solver;
      };
      static std::unordered_map<const HSlab*, LDLTCache> ldlt_cache;
      auto& cache = ldlt_cache[hslab.get()];
      if (!cache.solver || cache.rows != n ||
          cache.nonzeros != A.nonZeros()) {
        cache.rows = n;
        cache.nonzeros = A.nonZeros();
        cache.solver = std::make_unique<LDLT>();
        cache.solver->analyzePattern(A);
      }
      cache.solver->factorize(A);
      if (cache.solver->info() == Eigen::Success) {
        tempVec = cache.solver->solve(b);
      } else {
        Eigen::SparseLU<Eigen::SparseMatrix<double>> lu;
        lu.compute(A);
        if (lu.info() == Eigen::Success) {
          tempVec = lu.solve(b);
        } else {
          tempVec = Eigen::MatrixXd(A).colPivHouseholderQr().solve(b);
        }
      }
      simulation::time_hslab_solve.stop();
    }

    simulation::time_hslab_update.start();
    i = -1;
    for (auto& layer : hslab->layers) {
      for (auto& snode : layer->snodes) {
        snode->temp_gues = tempVec(++i);
      }
    }
    update_hslab_coupling(*hslab);
    simulation::time_hslab_update.stop();
  }

  simulation::time_solid_energy.stop();
  
}

/// Linearize heat entering the wall as binc - Ainc * T_wall.
/// Return (Ainc, binc) before time weighting. A is the boundary area.
///
/// hflux prescribes inward flux scaled by AFF. conv uses the ambient
/// temperature. pipe uses the static temperature of bval1[bound_ind]
/// and saves the supplied or evaluated coefficient for exec_ht().
/// node and pipenl are placeholders and contribute zero.
std::pair<double, double>
exec_bc(const std::string& bvar,
        const Input& bval,
		const vector<std::shared_ptr<Face>>& bval1,
        double A,
        const std::shared_ptr<SNode>& wall_node,
        int bound_ind,
        const double* pipe_htc)
{
  double Ainc = 0.0;
  double binc = 0.0;

  if (bvar == "hflux") {

    binc = eval(bval) * A * wall_node->AFF;

  }
  else if (bvar == "conv") {

    binc = A * eval(bval) * settings::T_ambient;
    Ainc = eval(bval) * A;

  }
  else if (bvar == "node") {

  }
  else if (bvar == "pipe" || bvar == "pipenl") {

    auto flow_elem = bval1[bound_ind];

    if (bvar == "pipe") {

      double h = pipe_htc ? *pipe_htc : eval(bval, flow_elem, wall_node.get());

	  wall_node->htc = h;

      double Tf = flow_elem->stemp_gues;
      double hA = wall_node->htc * A;

      binc = hA * Tf;
      Ainc = hA;

    }
    else if (bvar == "pipenl") {
    }

  }
  else {
    throw std::runtime_error("BC not specified. stopping: " + bvar);
  }

  return {Ainc, binc};
}

/// Return the heat rate leaving the solid, opposite to the inflow in exec_bc().
/// For pipe coupling, average the new rate with the previous wall estimate
/// before publication to the corresponding fluid face. Ambient
/// convection and prescribed flux are unrelaxed. node and pipenl return zero.
double exec_ht(const std::string& bvar,
               const Input& bval,
               const vector<std::shared_ptr<Face>>& bval1,
               double A,
               const std::shared_ptr<SNode>& wall_node,
               int bound_ind)
{
    double heat_transfer = 0.0;
    double relax = 0.5;

    if (bvar == "pipe" || bvar == "pipenl") {

        auto flow_elem = bval1[bound_ind];

        if (bvar == "pipe") {
            double h = wall_node->htc;
            double Tf = flow_elem->stemp_gues;
            double hA = h * A;
            heat_transfer = relax * (wall_node->temp_gues - Tf) * hA + (1.0 - relax) * wall_node->heat_transfer;

        }

    } else if (bvar == "conv") {

        heat_transfer = eval(bval) * (wall_node->temp_gues - settings::T_ambient) * A;

    } else if (bvar == "hflux") {
        heat_transfer = -eval(bval) * A * wall_node->AFF;

    } else if (bvar == "node") {
    } else {
        std::cerr << "unknown option in heat transfer. stopping" << std::endl;
        std::exit(EXIT_FAILURE);
    }

    return heat_transfer;
}

  }
}
