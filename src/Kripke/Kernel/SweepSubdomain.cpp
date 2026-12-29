//
// Copyright (c) 2014-26, Lawrence Livermore National Security, LLC
// and Kripke project contributors. See the Kripke/COPYRIGHT file for details.
//
// SPDX-License-Identifier: (BSD-3-Clause)
//

#include <Kripke/Kernel.h>

#include <Kripke.h>
#include <Kripke/Arch/SweepSubdomains.h>
#include <Kripke/Timing.h>
#include <Kripke/VarTypes.h>
#include <type_traits>

using namespace Kripke;
using namespace Kripke::Core;

namespace {
// The bundled CAMP CUDA and HIP pools each contain 16 streams and expose
// no public capacity query. Keep this value in sync when updating CAMP;
// changing it here does not resize CAMP's pools.
constexpr int sweep_stream_pool_size = 16;

template<typename AL>
using SweepResource = RAJA::resources::resource_from_pol_t<
    typename Kripke::Arch::Policy_SweepSubdomains<AL>::ExecPolicy>;
}

struct SweepSdom {

  static const std::string KernelName;

  template<typename AL>
  RAJA_INLINE
  void operator()(AL al, Kripke::Core::DataStore &data_store,
                  Kripke::SdomId              sdom_id,
                  int                         stream_slot,
                  RAJA::resources::Event      &done) const
  {

    using ExecPolicy = typename Kripke::Arch::Policy_SweepSubdomains<AL>::ExecPolicy;
  
    auto sdom_al = getSdomAL(al, sdom_id);

    int num_directions = data_store.getVariable<Set>("Set/Direction").size(sdom_id);
    int num_groups = data_store.getVariable<Set>("Set/Group").size(sdom_id);
    int local_imax = data_store.getVariable<Set>("Set/ZoneI").size(sdom_id);
    int local_jmax = data_store.getVariable<Set>("Set/ZoneJ").size(sdom_id);
    int local_kmax = data_store.getVariable<Set>("Set/ZoneK").size(sdom_id);

    auto xcos = sdom_al.getView(data_store.getVariable<Field_Direction2Double>("quadrature/xcos"));
    auto ycos = sdom_al.getView(data_store.getVariable<Field_Direction2Double>("quadrature/ycos"));
    auto zcos = sdom_al.getView(data_store.getVariable<Field_Direction2Double>("quadrature/zcos"));
    auto view_id = data_store.getVariable<Field_Direction2Int>("quadrature/id").getView(sdom_id);
    auto view_jd = data_store.getVariable<Field_Direction2Int>("quadrature/jd").getView(sdom_id);
    auto view_kd = data_store.getVariable<Field_Direction2Int>("quadrature/kd").getView(sdom_id);

    auto dx = sdom_al.getView(data_store.getVariable<Field_ZoneI2Double>("dx"));
    auto dy = sdom_al.getView(data_store.getVariable<Field_ZoneJ2Double>("dy"));
    auto dz = sdom_al.getView(data_store.getVariable<Field_ZoneK2Double>("dz"));

    auto sigt = sdom_al.getView(data_store.getVariable<Kripke::Field_SigmaTZonal>("sigt_zonal"));
    auto psi = sdom_al.getView(data_store.getVariable<Kripke::Field_Flux>("psi"));
    auto rhs = sdom_al.getView(data_store.getVariable<Kripke::Field_Flux>("rhs"));

    auto psi_lf = sdom_al.getView(data_store.getVariable<Field_IPlane>("i_plane"));
    auto psi_fr = sdom_al.getView(data_store.getVariable<Field_JPlane>("j_plane"));
    auto psi_bo = sdom_al.getView(data_store.getVariable<Field_KPlane>("k_plane"));

    // Assumption: all directions in this sdom have same mesh traversal

    Direction d0{0};
    int id = view_id(d0);
    int jd = view_jd(d0);
    int kd = view_kd(d0);

    ZoneI start_i((id>0) ? 0 : local_imax-1);
    ZoneJ start_j((jd>0) ? 0 : local_jmax-1);
    ZoneK start_k((kd>0) ? 0 : local_kmax-1);

    ZoneI end_i((id>0) ? local_imax : -1);
    ZoneJ end_j((jd>0) ? local_jmax : -1);
    ZoneK end_k((kd>0) ? local_kmax : -1);

    auto zone_layout = data_store.getVariable<ProductSet<3>>("Set/Zone").getLayout(sdom_id);

    auto segments = camp::make_tuple(
            RAJA::TypedRangeSegment<Direction>(0, num_directions),
            RAJA::TypedRangeSegment<Group>(0, num_groups),
            RAJA::TypedRangeStrideSegment<ZoneK>(*start_k, *end_k, kd),
            RAJA::TypedRangeStrideSegment<ZoneJ>(*start_j, *end_j, jd),
            RAJA::TypedRangeStrideSegment<ZoneI>(*start_i, *end_i, id)


    );

    auto body = KRIPKE_LAMBDA (Direction d, Group g, ZoneK k, ZoneJ j, ZoneI i) {

            double xcos_dxi = 2.0 * xcos(d) / dx(i);
            double ycos_dyj = 2.0 * ycos(d) / dy(j);
            double zcos_dzk = 2.0 * zcos(d) / dz(k);

            Zone z(zone_layout(*k, *j, *i));

            /* Calculate new zonal flux */
            double psi_d_g_z = (rhs(d,g,z)
                + psi_lf(d, g, j, k) * xcos_dxi
                + psi_fr(d, g, i, k) * ycos_dyj
                + psi_bo(d, g, i, j) * zcos_dzk)
                / (xcos_dxi + ycos_dyj + zcos_dzk + sigt(g, z));

            psi(d, g, z) = psi_d_g_z;

            /* Apply diamond-difference relationships */
            psi_lf(d, g, j, k) = 2.0 * psi_d_g_z - psi_lf(d, g, j, k);
            psi_fr(d, g, i, k) = 2.0 * psi_d_g_z - psi_fr(d, g, i, k);
            psi_bo(d, g, i, j) = 2.0 * psi_d_g_z - psi_bo(d, g, i, j);

        };

    // Use the resource type for this execution policy: Host, Cuda, or Hip.
    using Res = RAJA::resources::resource_from_pol_t<ExecPolicy>;
    // GPU: a nonnegative slot selects that stream in CAMP's pool; a negative
    // slot uses the default resource, as RAJA::kernel did.
    // CPU: Host ignores the slot, and the sweep executes synchronously.
    // Res{} selects a pooled GPU stream, so the fallback needs get_default().
    Res res = stream_slot >= 0 ? Res(stream_slot) : Res::get_default();
    RAJA::kernel_resource<ExecPolicy>(segments, res, body);

    // For a pooled GPU launch, return a completion event that SweepSolver
    // waits on before marking this subdomain complete and communicating.
    // Recording the event does not wait for the sweep to finish.
    // Host and default-stream calls leave done empty, as before; an empty
    // event does not mean that a default-stream GPU sweep has finished.
    if constexpr(!std::is_same<Res, RAJA::resources::Host>::value){
      if(stream_slot >= 0){
        done = res.get_event_erased();
      }
    }
  }
};

const std::string SweepSdom::KernelName = "sweepSubdomain";

RAJA::resources::Event Kripke::Kernel::sweepSubdomain(
    Kripke::Core::DataStore &data_store, Kripke::SdomId sdom_id,
    int stream_slot)
{
  KRIPKE_TIMER(data_store, SweepSubdomain);

  ArchLayoutV al_v = data_store.getVariable<ArchLayout>("al").al_v;

  RAJA::resources::Event done;
  Kripke::dispatch(al_v, SweepSdom{}, data_store, sdom_id, stream_slot, done);
  return done;
}

int Kripke::Kernel::numSweepStreams(Kripke::Core::DataStore &data_store)
{
  ArchLayoutV al_v = data_store.getVariable<ArchLayout>("al").al_v;
  int n = 0;
  // CPU policies run synchronously and need no streams (n = 0).
  // GPU policies use asynchronous streams and report the pool capacity.
  Kripke::dispatch(al_v, [&n](auto al){
    n = std::is_same<SweepResource<decltype(al)>, RAJA::resources::Host>::value
        ? 0 : sweep_stream_pool_size;
  });
  return n;
}

void Kripke::Kernel::prepareSweepSubdomains(
    Kripke::Core::DataStore &data_store,
    std::vector<Kripke::SdomId> const &subdomains)
{
  ArchLayoutV al_v = data_store.getVariable<ArchLayout>("al").al_v;
  Kripke::dispatch(al_v, [&](auto al){
    using Res = SweepResource<decltype(al)>;
    if constexpr(!std::is_same<Res, RAJA::resources::Host>::value){
      // Keep this list in sync with the device views in SweepSdom. Request
      // every field before any pooled launch: CHAI may move host-touched
      // data asynchronously when its device pointer is first requested.
      for(SdomId sd : subdomains){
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
      // Copies and boundary clears must finish on the default stream
      // before any independent sweep starts on a pooled stream.
      Res::get_default().wait();
    }
  });
}
