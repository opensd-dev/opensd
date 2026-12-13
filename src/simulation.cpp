//! \file simulation.cpp
//! \brief Simulation time stepping and restart output.
#include "opensd/simulation.h"

#include <iostream>
#include <ctime>
#include <cstdlib> // for std::exit
#include <iomanip> // for setting precision in output

#include "opensd/capi.h"
#include "opensd/action.h"
#include "opensd/convergence.h"
#include "opensd/error.h"
#include "opensd/flow_solver.h"
#include "opensd/ht_solver.h"
#include "opensd/hdf5_interface.h"
#include "opensd/message_passing.h"
#include "opensd/output.h"
#include "opensd/post.h"
#include "opensd/settings.h"
#include "opensd/timer.h"
#include <fstream>
#include <petscksp.h>

//==============================================================================
// C API functions
//==============================================================================

//! \brief Advance through the configured time slots and write the final restart state.
//!
//! Each coupled iteration converges mass and momentum before solving energy
//! when temperature solving is enabled. In multirank transients, the HSLAB
//! owner solves the solid energy system while fluid ranks compute a predictor
//! using the previous interface state. The fluid ranks then correct the
//! predictor using the new wall state. Setting `OPENSD_LAGGED_COUPLING` skips
//! the correction. All ranks use the global residual maxima to decide when
//! to advance to the next time slot.

int opensd_run()
{
  using namespace opensd;

  const double start_time = MPI_Wtime();

  opensd::simulation::time_total.start();
  opensd_simulation_init();

  if (settings::flag_write && mpi::rank == 0) openFile("outputfile");

  // Loop through time slots
  for (int i = 0; i < settings::tim_slot.size(); ++i) {
    simulation::current_time = settings::tim_slot[i];
    
    bool trans_sim = settings::run_mode == RunMode::TRANSIENT;
    if (trans_sim) {
      simulation::delt = (i == 0) ? settings::tim_slot[i] : settings::tim_slot[i] - settings::tim_slot[i-1];
    } else {
      simulation::delt = 1.0E8;
    }
    double alpha_mom = trans_sim ? settings::alpha_mom : 1.0;
    double alpha_heat = trans_sim ? settings::alpha_heat : 1.0;
    double alpha_ener = trans_sim ? settings::alpha_ener : 1.0;
    if (mpi::rank == 0) {
    if (settings::verbosity >= 1) std::cout << "time=" << std::setprecision(5) << simulation::current_time << " ";
    }
    for (auto& action : opensd::model::actions) {
      action->update(simulation::current_time, simulation::delt);
    }

    bool converged;
    double eps_m, eps_p, eps_h, eps_t;
    for (int main_iter = 0; main_iter < settings::no_main_iter; ++main_iter) {
      
      for (int flow_iter = 0; flow_iter < settings::no_flow_iter; ++flow_iter) {
        exec_massmom(simulation::current_time, simulation::delt, trans_sim, alpha_mom, main_iter, flow_iter);
		simulation::time_convergence.start();
        // if (mpi::rank == 0) {
          std::tie(std::ignore, eps_m, eps_p, std::ignore, std::ignore) = check_conv(simulation::current_time, simulation::delt, trans_sim, alpha_mom, 0.0, "massmom");
		// }

		if (settings::verbosity >= 6) {
          std::ofstream fout("convergence_rank_" + std::to_string(mpi::rank) + ".txt");
          fout << "massmom iteration " << flow_iter + 1 << " eps_m=" << eps_m << " eps_p=" << eps_p << std::endl;
          fout.close();
		}

        // Use global residual maxima so all ranks leave the flow loop together.
        PetscReal eps_local[] = {eps_m, eps_p};
        PetscReal eps_global[2];
        MPI_Allreduce(eps_local, eps_global, 2, MPIU_REAL, MPIU_MAX,
                      mpi::intracomm);
        eps_m = eps_global[0];
        eps_p = eps_global[1];
        converged = eps_m < settings::conv_crit_flow &&
                    eps_p < settings::conv_crit_flow;
		simulation::time_convergence.stop();
		
        // if (flow_iter == 0) {
          // MPI_Abort(mpi::intracomm, 0);
          // std::exit(0);
        // }


        // MPI_Barrier(mpi::intracomm);
        // MPI_Bcast(&converged, 1, MPI_C_BOOL, 0, mpi::intracomm);
		
		if (mpi::rank == 0) {
          if (converged) {
            if (settings::verbosity >= 2 || (settings::verbosity >= 1 && !trans_sim)) {
              std::cout << "massmom converged in " << flow_iter + 1 << " iter. " << eps_m << " " << eps_p << std::endl;
            }
          } else {
            if (settings::verbosity >= 3 || (settings::verbosity >= 2 && !trans_sim)) {
              std::cout << "massmom iteration " << flow_iter + 1 << " " << eps_m << " " << eps_p << std::endl;
            }
          }
        }
		
		if (converged) break;
		
      }

      if (!converged) {
        std::cerr << "massmom not converged. stopping " << eps_m << " " << eps_p << std::endl;
        std::exit(EXIT_FAILURE);
      }

      if (settings::temp_solve) {
        bool fluid_energy_predicted = false;
        solid::sync_fluid_state();
        if (mpi::n_procs > 1 && trans_sim) {
          // Overlap the HSLAB solve on its owner with a fluid energy predictor
          // that uses the previous interface state. Publish the new wall state
          // before the corrective solve.
          solid::exec_energy(simulation::current_time, simulation::delt,
                             trans_sim, alpha_heat, main_iter, false);
          exec_energy(simulation::current_time, simulation::delt, trans_sim, alpha_ener, main_iter);
          fluid_energy_predicted = true;
          solid::sync_solid_state();
        } else {
          solid::exec_energy(simulation::current_time, simulation::delt,
                             trans_sim, alpha_heat, main_iter);
        }
        // Setting OPENSD_LAGGED_COUPLING skips only the transient correction.
        if (!fluid_energy_predicted ||
            std::getenv("OPENSD_LAGGED_COUPLING") == nullptr)
          exec_energy(simulation::current_time, simulation::delt, trans_sim,
                      alpha_ener, main_iter);
        // Return the updated fluid boundary temperatures to the HSLAB owners
        // before evaluating the coupled residuals.
        solid::sync_boundary_temperatures();
        // std::exit(1);

        std::tie(converged, eps_m, eps_p, eps_h, eps_t) = check_conv(simulation::current_time, simulation::delt, trans_sim, alpha_mom, alpha_ener, "all", alpha_heat);

        double eps_local[] = {eps_m, eps_p, eps_h, eps_t};
        double eps_global[4];
        MPI_Allreduce(eps_local, eps_global, 4, MPI_DOUBLE, MPI_MAX,
                      mpi::intracomm);
        eps_m = eps_global[0];
        eps_p = eps_global[1];
        eps_h = eps_global[2];
        eps_t = eps_global[3];

        const double conv_crit_temp = trans_sim
          ? settings::conv_crit_temp_trans
          : settings::conv_crit_temp_SS;
        converged = eps_m < settings::conv_crit_flow &&
                    eps_p < settings::conv_crit_flow &&
                    eps_h < conv_crit_temp &&
                    eps_t < settings::conv_crit_ht;
      }

      if (converged) {
        if (settings::temp_solve) {
          if (settings::verbosity >= 1 || (settings::verbosity >= 0 && !trans_sim)) {
            std::cout << "main converged in " << main_iter + 1 << " iter. " << eps_m << " " << eps_p << " " << eps_h << " " << eps_t << std::endl;
          }
        } else {
		  if (mpi::rank == 0) {
            if (settings::verbosity >= 1 || (settings::verbosity >= 0 && !trans_sim)) {
              std::cout << "main converged in " << main_iter + 1 << " iter. " << eps_m << " " << eps_p << std::endl;
            }
		  }
        }
        break;
      } else {
        if (settings::verbosity >= 2 || (settings::verbosity >= 1 && !trans_sim)) {
          std::cout << "main iteration " << main_iter + 1 << " " << eps_m << " " << eps_p << " " << eps_h << " " << eps_t << std::endl;
        }
      }
    }

    if (!converged) {
      std::cerr << "main not converged. stopping " << eps_m << " " << eps_p << " " << eps_h << " " << eps_t << " " << std::endl;
      std::exit(EXIT_FAILURE);
    }

    simulation::time_update_old.start();
    update_old();
    simulation::time_update_old.stop();

    updateCalcs(simulation::current_time, simulation::delt);

    // for (auto& lmass : HTcomp.LumpedMass::_registry) {
      // lmass.update(time, delt);
    // }

    // All owners contribute to the output row, even when rank zero owns no fluid.
    if (settings::flag_write) writeOutput(simulation::current_time, simulation::delt);
  }
  if (mpi::rank == 0) {
    std::cout << "Execution time = " << MPI_Wtime() - start_time << std::endl;
  }

  // Gather owned node and face states in model index order so rank 0 can
  // write a complete restart file, including entities owned by other ranks.
  for (auto& circuit : model::circuits) {
    enum NodeStateField {
      NodeHeatInput,
      NodeTotalPressure,
      NodeStaticPressure,
      NodeTotalTemperature,
      NodeStaticTemperature,
      NodeTotalEnthalpy,
      NodeStaticEnthalpy,
      NodeVelocity,
      NodeMassSource,
      NodeFieldCount
    };
    constexpr size_t node_stride = NodeFieldCount;
    std::vector<double> local_nodes(circuit->nodes.size() * node_stride, 0.0);
    for (const auto& node : circuit->nodes_owned) {
      const size_t i = static_cast<size_t>(node->node_ind) * node_stride;
      local_nodes[i + NodeHeatInput] = node->heat_input;
      local_nodes[i + NodeTotalPressure] = node->tpres_gues;
      local_nodes[i + NodeStaticPressure] = node->spres_gues;
      local_nodes[i + NodeTotalTemperature] = node->ttemp_gues;
      local_nodes[i + NodeStaticTemperature] = node->stemp_gues;
      local_nodes[i + NodeTotalEnthalpy] = node->tenth_gues;
      local_nodes[i + NodeStaticEnthalpy] = node->senth_gues;
      local_nodes[i + NodeVelocity] = node->velocity;
      local_nodes[i + NodeMassSource] = node->msource;
    }
    std::vector<double> global_nodes(local_nodes.size());
    MPI_Reduce(local_nodes.data(), global_nodes.data(),
               static_cast<int>(local_nodes.size()), MPI_DOUBLE, MPI_SUM, 0,
               mpi::intracomm);

    enum FaceStateField {
      FaceVolumeFlowOld,
      FaceVolumeFlowGuess,
      FaceMassFlow,
      FaceVelocity,
      FaceHeatInputOld,
      FaceHeatInput,
      FaceChoked,
      FacePressureResidual,
      FaceCriticalMassFlux,
      FaceCriticalPressure,
      FaceTotalPressureOld,
      FaceStaticPressureOld,
      FaceTotalTemperatureOld,
      FaceStaticTemperatureOld,
      FaceTotalPressureGuess,
      FaceStaticPressureGuess,
      FaceTotalTemperatureGuess,
      FaceStaticTemperatureGuess,
      FaceAplus,
      FaceAminus,
      FaceBplus,
      FaceBminus,
      FaceFrictionFactor,
      FaceFieldCount
    };
    constexpr size_t face_stride = FaceFieldCount;
    std::vector<double> local_faces(circuit->faces.size() * face_stride, 0.0);
    for (size_t j = 0; j < circuit->faces_owned.size(); ++j) {
      const auto& face = circuit->faces_owned[j];
      const size_t i = static_cast<size_t>(circuit->face_indices_owned[j]) * face_stride;
      local_faces[i + FaceVolumeFlowOld] = face->vflow_old;
      local_faces[i + FaceVolumeFlowGuess] = face->vflow_gues;
      local_faces[i + FaceMassFlow] = face->mflow;
      local_faces[i + FaceVelocity] = face->velocity;
      local_faces[i + FaceHeatInputOld] = face->heat_input_old;
      local_faces[i + FaceHeatInput] = face->heat_input;
      local_faces[i + FaceChoked] = face->choked ? 1.0 : 0.0;
      local_faces[i + FacePressureResidual] = face->presidue;
      local_faces[i + FaceCriticalMassFlux] = face->Gcr;
      local_faces[i + FaceCriticalPressure] = face->pcr;
      local_faces[i + FaceTotalPressureOld] = face->tpres_old;
      local_faces[i + FaceStaticPressureOld] = face->spres_old;
      local_faces[i + FaceTotalTemperatureOld] = face->ttemp_old;
      local_faces[i + FaceStaticTemperatureOld] = face->stemp_old;
      local_faces[i + FaceTotalPressureGuess] = face->tpres_gues;
      local_faces[i + FaceStaticPressureGuess] = face->spres_gues;
      local_faces[i + FaceTotalTemperatureGuess] = face->ttemp_gues;
      local_faces[i + FaceStaticTemperatureGuess] = face->stemp_gues;
      local_faces[i + FaceAplus] = face->aplus;
      local_faces[i + FaceAminus] = face->aminus;
      local_faces[i + FaceBplus] = face->bplus;
      local_faces[i + FaceBminus] = face->bminus;
      if (const auto pface = std::dynamic_pointer_cast<PFace>(face)) {
        local_faces[i + FaceFrictionFactor] = pface->fricfact_gues;
      }
    }
    std::vector<double> global_faces(local_faces.size());
    MPI_Reduce(local_faces.data(), global_faces.data(),
               static_cast<int>(local_faces.size()), MPI_DOUBLE, MPI_SUM, 0,
               mpi::intracomm);

    if (mpi::rank == 0) {
      for (size_t j = 0; j < circuit->nodes.size(); ++j) {
        auto& node = circuit->nodes[j];
        const size_t i = j * node_stride;
        node->heat_input = global_nodes[i + NodeHeatInput];
        node->tpres_gues = global_nodes[i + NodeTotalPressure];
        node->spres_gues = global_nodes[i + NodeStaticPressure];
        node->ttemp_gues = global_nodes[i + NodeTotalTemperature];
        node->stemp_gues = global_nodes[i + NodeStaticTemperature];
        node->tenth_gues = global_nodes[i + NodeTotalEnthalpy];
        node->senth_gues = global_nodes[i + NodeStaticEnthalpy];
        node->velocity = global_nodes[i + NodeVelocity];
        node->msource = global_nodes[i + NodeMassSource];
      }
      for (size_t j = 0; j < circuit->faces.size(); ++j) {
        auto& face = circuit->faces[j];
        const size_t i = j * face_stride;
        face->vflow_old = global_faces[i + FaceVolumeFlowOld];
        face->vflow_gues = global_faces[i + FaceVolumeFlowGuess];
        face->mflow = global_faces[i + FaceMassFlow];
        face->velocity = global_faces[i + FaceVelocity];
        face->heat_input_old = global_faces[i + FaceHeatInputOld];
        face->heat_input = global_faces[i + FaceHeatInput];
        face->choked = global_faces[i + FaceChoked] != 0.0;
        face->presidue = global_faces[i + FacePressureResidual];
        face->Gcr = global_faces[i + FaceCriticalMassFlux];
        face->pcr = global_faces[i + FaceCriticalPressure];
        face->tpres_old = global_faces[i + FaceTotalPressureOld];
        face->spres_old = global_faces[i + FaceStaticPressureOld];
        face->ttemp_old = global_faces[i + FaceTotalTemperatureOld];
        face->stemp_old = global_faces[i + FaceStaticTemperatureOld];
        face->tpres_gues = global_faces[i + FaceTotalPressureGuess];
        face->spres_gues = global_faces[i + FaceStaticPressureGuess];
        face->ttemp_gues = global_faces[i + FaceTotalTemperatureGuess];
        face->stemp_gues = global_faces[i + FaceStaticTemperatureGuess];
        face->aplus = global_faces[i + FaceAplus];
        face->aminus = global_faces[i + FaceAminus];
        face->bplus = global_faces[i + FaceBplus];
        face->bminus = global_faces[i + FaceBminus];
        if (const auto pface = std::dynamic_pointer_cast<PFace>(face)) {
          pface->fricfact_gues = global_faces[i + FaceFrictionFactor];
        }
      }
    }
  }

  if (mpi::rank == 0) {
  try {
    std::string fname = "circuits.h5";
    hid_t file_id = opensd::create_or_open_file(fname.c_str());
  
    // Create /circuits group if it doesn't exist
    if (!H5Lexists(file_id, "/circuits", H5P_DEFAULT)) {
      hid_t circuits_group = H5Gcreate(file_id, "/circuits", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
      if (circuits_group < 0) throw std::runtime_error("Failed to create /circuits group");
      H5Gclose(circuits_group);
    }
  
    for (size_t i = 0; i < model::circuits.size(); ++i) {
      std::string group_name = "/circuits/circuit_" + std::to_string(i);
      hid_t group_id = H5Gcreate(file_id, group_name.c_str(), H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
      if (group_id < 0) throw std::runtime_error("Failed to create group: " + group_name);
  
      model::circuits[i]->save_to_hdf5(group_id);
  
      H5Gclose(group_id);
    }

    if (!H5Lexists(file_id, "/hslabs", H5P_DEFAULT)) {
      hid_t hslabs_group = H5Gcreate(file_id, "/hslabs", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
      if (hslabs_group < 0) throw std::runtime_error("Failed to create /hslabs group");
      H5Gclose(hslabs_group);
    }

    for (size_t i = 0; i < model::hslabs.size(); ++i) {
      std::string group_name = "/hslabs/hslab_" + std::to_string(i);
      hid_t group_id = H5Gcreate(file_id, group_name.c_str(), H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
      if (group_id < 0) throw std::runtime_error("Failed to create group: " + group_name);

      model::hslabs[i]->save_to_hdf5(group_id);

      H5Gclose(group_id);
    }
   
    opensd::close_file(file_id);
    if (settings::verbosity >= 1)
      std::cout << "Circuits and HSlabs saved to HDF5 successfully.\n";
  
  } catch (const std::exception& e) {
    std::cerr << "HDF5 error during save: " << e.what() << std::endl;
  }
  }

  opensd_simulation_finalize();
  opensd::simulation::time_total.stop();

  return 0;

}



int opensd_simulation_init()
{
  using namespace opensd;

  // Skip if simulation has already been initialized
  if (simulation::initialized)
    return 0;


  // Determine how much work each process should do
  calculate_work();
  
  opensd_reset();

  /*   // If this is a restart run, load the state point data and binary source
    // file
    if (settings::restart_run) {
      load_state_point();
      write_message("Resuming simulation...", 6);
    } else {
      // Only initialize primary source bank for eigenvalue simulations
      if (settings::run_mode == RunMode::EIGENVALUE &&
          settings::solver_type == SolverType::MONTE_CARLO) {
        initialize_source();
      }
    }
  */

  /*   // Display header
  if (mpi::master) {
    if (settings::run_mode == RunMode::FIXED_SOURCE) {
      if (settings::solver_type == SolverType::MONTE_CARLO) {
        header("FIXED SOURCE TRANSPORT SIMULATION", 3);
      } else if (settings::solver_type == SolverType::RANDOM_RAY) {
        header("FIXED SOURCE TRANSPORT SIMULATION (RANDOM RAY SOLVER)", 3);
      }
    } else if (settings::run_mode == RunMode::EIGENVALUE) {
      if (settings::solver_type == SolverType::MONTE_CARLO) {
        header("K EIGENVALUE SIMULATION", 3);
      } else if (settings::solver_type == SolverType::RANDOM_RAY) {
        header("K EIGENVALUE SIMULATION (RANDOM RAY SOLVER)", 3);
      }
      if (settings::verbosity >= 7)
        print_columns();
    }
  }
 */

  // Set flag indicating initialization is done
  simulation::initialized = true;
  return 0;
}

int opensd_simulation_finalize()
{
  using namespace opensd;

  // Skip if simulation was never run
  if (!simulation::initialized)
    return 0;

  // Start finalization timer
  simulation::time_finalize.start();

  for (auto& circuit : model::circuits_owned) {
    auto &A = circuit->A;  // alias
    auto &b = circuit->b;  // alias
    auto &pc = circuit->pc;  // alias
    auto &Ah = circuit->Ah;  // alias
    auto &bh = circuit->bh;  // alias
    auto &enth = circuit->enth;  // alias
    auto &ksp = circuit->ksp;  // alias
    auto &ksph = circuit->ksph;  // alias
    
    KSPDestroy(&ksp);
    KSPDestroy(&ksph);
    MatDestroy(&A);
    VecDestroy(&b);
    VecDestroy(&pc);
    MatDestroy(&Ah);
    VecDestroy(&bh);
    VecDestroy(&enth);
    VecDestroy(&circuit->pc_local);
    
    VecDestroy(&circuit->vflow_gues_local);
    VecDestroy(&circuit->aminus_local);
    VecDestroy(&circuit->aplus_local);
    VecDestroy(&circuit->bplus_local);
    VecDestroy(&circuit->bminus_local);
    VecDestroy(&circuit->velocity_local);
    VecDestroy(&circuit->rhomass_local);
  
  }

  // #ifdef OPENMC_MPI
    // broadcast_results();
  // #endif

  // Stop timers and show timing statistics
  simulation::time_finalize.stop();
  simulation::time_total.stop();
  print_runtime();

  // Reset flags
  simulation::initialized = false;
  return 0;
}



namespace opensd {

//==============================================================================
// Global variables
//==============================================================================

namespace simulation {

double current_time; //!< current time
double delt {1.E8}; //!< time step
bool initialized {false};

} // namespace simulation

} // namespace opensd
