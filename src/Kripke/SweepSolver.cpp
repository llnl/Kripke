//
// Copyright (c) 2014-26, Lawrence Livermore National Security, LLC
// and Kripke project contributors. See the Kripke/COPYRIGHT file for details.
//
// SPDX-License-Identifier: (BSD-3-Clause)
//

#include <Kripke/SweepSolver.h>

#include <Kripke.h>
#include <Kripke/Kernel.h>
#include <Kripke/ParallelComm.h>
#include <Kripke/Timing.h>
#include <Kripke/VarTypes.h>
#include <algorithm>
#include <vector>
#include <stdio.h>

using namespace Kripke;

/**
  Perform full parallel sweep algorithm on subset of subdomains.
*/
void Kripke::SweepSolver (Kripke::Core::DataStore &data_store, std::vector<SdomId> subdomain_list, bool block_jacobi)
{
  KRIPKE_TIMER(data_store, SweepSolver);

  // Initialize plane data
  Kripke::Kernel::kConst(data_store.getVariable<Field_IPlane>("i_plane"), 0.0);
  Kripke::Kernel::kConst(data_store.getVariable<Field_JPlane>("j_plane"), 0.0);
  Kripke::Kernel::kConst(data_store.getVariable<Field_KPlane>("k_plane"), 0.0);

  // Create a new sweep communicator object
  ParallelComm *comm = NULL;
  if(block_jacobi){
    comm = new BlockJacobiComm(data_store);
  }
  else {
    comm = new SweepComm(data_store);
  }

  // Add all subdomains in our list
  for(size_t i = 0;i < subdomain_list.size();++ i){
//    Kripke::Core::Comm default_comm;
//    printf("SweepSolver: rank=%d, sdom=%d\n", (int)default_comm.rank(), (int)*subdomain_list[i]);
    SdomId sdom_id = subdomain_list[i];
    comm->addSubdomain(data_store, sdom_id);
  }

  auto &field_upwind = data_store.getVariable<Field_Adjacency>("upwind");
  size_t const stream_capacity = Kripke::Kernel::numSweepStreams(data_store);
  std::vector<RAJA::resources::Event> done;

  /* Loop until we have finished all of our work */
  while(comm->workRemaining()) {
    auto const sdom_ready = comm->readySubdomains();

    // Clear boundary conditions of the ready list
    for(SdomId sdom_id : sdom_ready){
      auto upwind = field_upwind.getView(sdom_id);

      if(upwind(Dimension{0}) == -1){
        Kripke::Kernel::kConst(data_store.getVariable<Field_IPlane>("i_plane"), sdom_id, 0.0);
      }
      if(upwind(Dimension{1}) == -1){
        Kripke::Kernel::kConst(data_store.getVariable<Field_JPlane>("j_plane"), sdom_id, 0.0);
      }
      if(upwind(Dimension{2}) == -1){
        Kripke::Kernel::kConst(data_store.getVariable<Field_KPlane>("k_plane"), sdom_id, 0.0);
      }
    }

    // The subdomains of a ready list are mutually independent, and a single
    // sweep kernel fills only a fraction of a GPU, so on a GPU architecture
    // the ready list is launched concurrently over the backend's stream pool.
    size_t const num_streams = std::min(stream_capacity, sdom_ready.size());

    if(num_streams > 1){
      Kripke::Kernel::prepareSweepSubdomains(data_store, sdom_ready);

      done.reserve(sdom_ready.size());
      for(size_t ii = 0; ii < sdom_ready.size(); ++ii){
        done.push_back(Kripke::Kernel::sweepSubdomain(data_store,
            sdom_ready[ii], static_cast<int>(ii % num_streams)));
      }

      // Wait in ready-list order and release each subdomain's communication
      // after its own event completes; later sweeps may still be running.
      for(size_t ii = 0; ii < sdom_ready.size(); ++ii){
        done[ii].wait();
        comm->markComplete(sdom_ready[ii]);
      }
      done.clear(); // Release completed events, retaining storage for the next batch.
    }
    else {
      for(SdomId sdom_id : sdom_ready){
        // Perform subdomain sweep
        Kripke::Kernel::sweepSubdomain(data_store, sdom_id);

        // Mark as complete (and do any communication)
        comm->markComplete(sdom_id);
      }
    }
  }

// async execution needs synchronization
#if defined(KRIPKE_USE_CUDA)
  RAJA::synchronize<RAJA::cuda_synchronize>();
#elif defined(KRIPKE_USE_HIP)
  RAJA::synchronize<RAJA::hip_synchronize>();
#endif

  delete comm;

//  printf("\nAfter sweep psi:\n");
//  data_store.getVariable<Field_Flux>("psi").dump();

}


