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

  /* Loop until we have finished all of our work */
  while(comm->workRemaining()) {
    std::vector<SdomId> sdom_ready;
    sdom_ready = comm->readySubdomains();

    // Clear boundary conditions of the ready list
    for (auto ii = 0; ii < sdom_ready.size(); ++ii) {
      SdomId sdom_id = sdom_ready[ii];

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
    int const num_streams = std::min<int>(
        Kripke::Kernel::numSweepStreams(data_store), sdom_ready.size());

    if(num_streams > 1){
      // CHAI moves a chunk to the device (asynchronously, on the default
      // stream) the first time its device pointer is requested after a host
      // touch: received planes, and on first use the quadrature and mesh
      // fields generated on the host.  Request every field the sweeps read
      // here, then synchronize, so no pooled sweep races a move or a
      // boundary clear.
      for (auto ii = 0; ii < sdom_ready.size(); ++ii) {
        SdomId sd = sdom_ready[ii];
        data_store.getVariable<Field_IPlane>("i_plane").getDeviceData(sd);
        data_store.getVariable<Field_JPlane>("j_plane").getDeviceData(sd);
        data_store.getVariable<Field_KPlane>("k_plane").getDeviceData(sd);
        data_store.getVariable<Field_Direction2Double>("quadrature/xcos").getDeviceData(sd);
        data_store.getVariable<Field_Direction2Double>("quadrature/ycos").getDeviceData(sd);
        data_store.getVariable<Field_Direction2Double>("quadrature/zcos").getDeviceData(sd);
        data_store.getVariable<Field_ZoneI2Double>("dx").getDeviceData(sd);
        data_store.getVariable<Field_ZoneJ2Double>("dy").getDeviceData(sd);
        data_store.getVariable<Field_ZoneK2Double>("dz").getDeviceData(sd);
        data_store.getVariable<Field_SigmaTZonal>("sigt_zonal").getDeviceData(sd);
        data_store.getVariable<Field_Flux>("psi").getDeviceData(sd);
        data_store.getVariable<Field_Flux>("rhs").getDeviceData(sd);
      }
      Kripke::Kernel::synchronizeDevice(data_store);

      std::vector<RAJA::resources::Event> done;
      done.reserve(sdom_ready.size());
      for (auto ii = 0; ii < sdom_ready.size(); ++ii) {
        done.push_back(Kripke::Kernel::sweepSubdomain(data_store,
            sdom_ready[ii], (int)(ii % num_streams)));
      }

      // Mark each subdomain complete (and do its communication) as soon as
      // its own sweep has finished, while the rest of the list still runs.
      for (auto ii = 0; ii < sdom_ready.size(); ++ii) {
        done[ii].wait();
        comm->markComplete(sdom_ready[ii]);
      }
    }
    else {
      for (auto ii = 0; ii < sdom_ready.size(); ++ii) {
        SdomId sdom_id = sdom_ready[ii];

        // Perform subdomain sweep
        Kripke::Kernel::sweepSubdomain(data_store, Kripke::SdomId{sdom_id});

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


