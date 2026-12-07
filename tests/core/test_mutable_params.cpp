#include "ocudu_gpu_channel/physical_link.h"
#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/mutable_params.h"
#include "ocudu_gpu_channel/runtime_control.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>

namespace {

void require(bool condition, const char* message)
{
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}

bool nearly(float a, float b, float tol = 1e-6F)
{
  return std::fabs(a - b) <= tol;
}

ocg::ModelStep make_path_loss_step(double db)
{
  ocg::ModelStep s;
  s.type = ocg::ModelStepType::PathLoss;
  s.params["path_loss_db"] = db;
  return s;
}

ocg::ModelStep make_cfo_step(double hz)
{
  ocg::ModelStep s;
  s.type = ocg::ModelStepType::Cfo;
  s.params["cfo_hz"] = hz;
  return s;
}

ocg::ModelStep make_awgn_step(double snr_db)
{
  ocg::ModelStep s;
  s.type = ocg::ModelStepType::Awgn;
  s.params["snr_db"] = snr_db;
  return s;
}

ocg::ModelStep make_tdl_step(double delay_samples, double gain_db, double phase_rad, double los_k_db)
{
  ocg::ModelStep s;
  s.type = ocg::ModelStepType::Tdl;
  ocg::TapSpec tap;
  tap.delay_samples = delay_samples;
  tap.gain_db = gain_db;
  tap.phase_rad = phase_rad;
  tap.los_k_db = los_k_db;
  s.taps.push_back(tap);
  return s;
}

}  // namespace

int main()
{
  // ── Case 1: full chain — every v1 param present ──────────────────────────
  {
    ocg::ModelConfig m;
    m.id = "full";
    m.chain.push_back(make_tdl_step(/*delay=*/5.5, /*gain_db=*/-3.0,
                                    /*phase_rad=*/0.25, /*los_k_db=*/9.0));
    m.chain.push_back(make_path_loss_step(/*db=*/12.0));
    m.chain.push_back(make_cfo_step(/*hz=*/250.0));
    m.chain.push_back(make_awgn_step(/*snr_db=*/20.0));

    const ocg::MutableParams live =
        ocg::populate_mutable_params_from_yaml(m, /*reference_power=*/1.0,
                                               /*sample_rate_hz=*/23040000);

    require(nearly(live.path_loss_db, 12.0F), "path_loss_db should be 12");
    require(nearly(live.cfo_hz, 250.0F), "cfo_hz should be 250");
    require(nearly(live.tap0_delay_samples, 5.5F),
            "tap0_delay_samples should round-trip the YAML fractional value");
    require(nearly(live.tap0_gain_db, -3.0F), "tap0_gain_db should be -3");
    require(nearly(live.tap0_phase_rad, 0.25F), "tap0_phase_rad should be 0.25");
    require(nearly(live.los_k_db, 9.0F), "los_k_db should be 9");
    // v1-fin-A: AWGN now stored as raw SNR-dB knob; backends derive sigma
    // per-slot from current input power at execute time.
    require(nearly(live.awgn_snr_db, 20.0F), "awgn_snr_db should mirror YAML snr_db");
  }

  // ── Case 2: empty chain — every field defaults to zero ──────────────────
  {
    ocg::ModelConfig m;
    m.id = "empty";
    const ocg::MutableParams live =
        ocg::populate_mutable_params_from_yaml(m, /*reference_power=*/0.0,
                                               /*sample_rate_hz=*/0);
    require(live.path_loss_db == 0.0F, "empty chain → path_loss_db zero");
    require(live.cfo_hz == 0.0F, "empty chain → cfo_hz zero");
    // Empty chain → default snr_db remains the struct default (60 dB,
    // matches the YAML default in populate_mutable_params_from_yaml).
    require(live.awgn_snr_db == 60.0F, "empty chain → awgn_snr_db default 60");
    require(live.tap0_delay_samples == 0.0F, "empty chain → tap0_delay_samples zero");
    require(live.tap0_gain_db == 0.0F, "empty chain → tap0_gain_db zero");
    require(live.tap0_phase_rad == 0.0F, "empty chain → tap0_phase_rad zero");
    require(live.los_k_db == 0.0F, "empty chain → los_k_db zero");
  }

  // ── Case 3: leading non-tdl step → tap0 params stay at default ──────────
  {
    ocg::ModelConfig m;
    m.id = "no-leading-tdl";
    m.chain.push_back(make_path_loss_step(/*db=*/7.0));
    m.chain.push_back(make_tdl_step(/*delay=*/2.0, /*gain_db=*/1.0,
                                    /*phase_rad=*/0.1, /*los_k_db=*/3.0));
    const ocg::MutableParams live =
        ocg::populate_mutable_params_from_yaml(m, /*reference_power=*/0.0,
                                               /*sample_rate_hz=*/0);
    require(nearly(live.path_loss_db, 7.0F), "non-leading-tdl chain still picks up path_loss");
    require(live.tap0_delay_samples == 0.0F, "tap params untouched when tdl is not leading");
    require(live.tap0_gain_db == 0.0F, "tap params untouched when tdl is not leading");
    require(live.los_k_db == 0.0F, "los params untouched when tdl is not leading");
  }

  // ── Case 4: POD size contract ───────────────────────────────────────────
  {
    static_assert(sizeof(ocg::MutableParams) == 32,
                  "MutableParams size locked at 32 bytes for the control-plane "
                  "binary copy contract; field changes must update the assert.");
  }

  // ── Case 5: a channel update reaches the values in effect ──────────────
  // One node thread's view: a window takes the pending values when an update
  // arrived, and changes nothing when none did.
  {
    ocg::PhysicalLinkRuntime link;
    link.live.path_loss_db = 10.0F;
    link.live.cfo_hz = 100.0F;
    link.control.shadow = link.live;
    const auto window = [&] { return ocg::snap_physical_link(link, "link", 8).values_changed; };

    require(!window(), "a window with no update changes nothing");
    require(nearly(link.live.path_loss_db, 10.0F), "values untouched with no update");

    const auto first = ocg::update_link(link.control, 0, [](ocg::LinkUpdate& update) {
      update.values.path_loss_db = -7.5F;
      update.values.cfo_hz = 250.0F;
    });
    require(first.seqno == 1, "the first update has sequence number 1");
    require(window(), "the next window takes the update");
    require(nearly(link.live.path_loss_db, -7.5F), "new path_loss in effect");
    require(nearly(link.live.cfo_hz, 250.0F), "new cfo_hz in effect");
    require(link.live_seqno == 1, "the node thread took sequence number 1");

    require(!window(), "a window after the update changes nothing");
    require(nearly(link.live.path_loss_db, -7.5F), "values held");

    // Two updates between windows: the window takes the last one.
    ocg::update_link(link.control, 0,
                     [](ocg::LinkUpdate& update) { update.values.path_loss_db = -3.0F; });
    ocg::update_link(link.control, 0,
                     [](ocg::LinkUpdate& update) { update.values.path_loss_db = -1.5F; });
    require(window(), "the window takes both updates");
    require(nearly(link.live.path_loss_db, -1.5F), "the last value is in effect");
    require(link.live_seqno == 3, "the node thread took the last sequence number");
  }

  std::cout << "test_mutable_params OK\n";
  return 0;
}
