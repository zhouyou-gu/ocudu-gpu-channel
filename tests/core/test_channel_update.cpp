// Channel updates: what one request changes, when it takes effect, and that a
// node thread never sees half of it.
//
// Every case sends requests through ControlServer::handle_message(), the way a
// client does, and reads what a node thread reads: the link state after
// snap_physical_link(). No ZMQ socket is opened.
//
// The last case runs a control thread against a node thread. Run it under
// ThreadSanitizer (scripts/remote/cpu-ctest.sh --tsan) to check the locking.

#include "ocudu_gpu_channel/control_server.h"
#include "ocudu_gpu_channel/physical_link.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

namespace {

int failures = 0;

void check(bool condition, const char* message)
{
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    ++failures;
  }
}

bool contains(const std::string& haystack, const std::string& needle)
{
  return haystack.find(needle) != std::string::npos;
}

// A server over one link, with logging off.
struct OneLink {
  ocg::PhysicalLinkRuntime link;
  ocg::ControlServer server;

  explicit OneLink(bool leading_tdl = true)
      : server(config(), ocg::ControlServer::LinkMap{{"l", &link.control}})
  {
    link.control.chain_has_leading_tdl = leading_tdl;
  }

  std::string send(const std::string& request) { return server.handle_message(request); }
  ocg::LinkSnapOutcome window() { return ocg::snap_physical_link(link, "l"); }

  static ocg::ControlServerConfig config()
  {
    ocg::ControlServerConfig c;
    c.logger = [](std::string_view) {};
    c.warmup_cap_slots = 0;
    return c;
  }
};

const char* kProfile = R"("taps":[{"delay_samples":0,"gain_db":-3}])";

// A correlation update follows the same request rules as every other update.
void correlation_swap_follows_the_request_rules()
{
  {
    OneLink f;
    f.link.control.correlation_declared = true;
    const auto reply = f.send(
        R"({"type":"correlation_swap","link_id":"l","kind":"iid","take_effect_at_slot":-1})");
    check(contains(reply, "\"ok\":false"), "correlation_swap with a negative slot must be rejected");
    check(f.link.control.seqno.load() == 0, "a rejected correlation_swap must not change the link");
  }
  {
    OneLink f;
    f.link.control.correlation_declared = true;
    f.send(R"({"type":"batch_begin","id":"b"})");
    const auto staged = f.send(
        R"({"type":"correlation_swap","link_id":"l","kind":"iid","batch_id":"b"})");
    check(contains(staged, "\"staged\":true"), "correlation_swap with a batch_id must be staged");
    check(f.link.control.seqno.load() == 0, "a staged correlation_swap must wait for the commit");
    f.send(R"({"type":"batch_commit","id":"b"})");
    check(f.link.control.seqno.load() == 1, "the commit must apply the staged correlation_swap");
    check(f.window().correlation_changed, "the committed correlation must reach the node thread");
  }
}

// The reply names the window in which the update takes effect, by one rule for
// single requests and for batches.
void reply_names_the_window_of_effect()
{
  {
    OneLink f;
    const auto reply = f.send(R"({"link_id":"l","param":"path_loss_db","value":3})");
    check(contains(reply, "\"applied_at_slot\":0"),
          "before the first window an update takes effect in window 0");
    check(f.window().values_changed, "window 0 must take the update");
  }
  {
    OneLink f;
    f.window(); // window 0
    const auto reply = f.send(R"({"link_id":"l","param":"path_loss_db","value":3})");
    check(contains(reply, "\"applied_at_slot\":1"),
          "after window 0 an update takes effect in window 1");
    check(f.window().values_changed, "window 1 must take the update");
  }
  {
    OneLink f;
    f.window();
    f.send(R"({"type":"batch_begin","id":"b"})");
    f.send(R"({"link_id":"l","param":"path_loss_db","value":3,"batch_id":"b"})");
    const auto reply = f.send(R"({"type":"batch_commit","id":"b"})");
    check(contains(reply, "\"applied_at_slot\":1"),
          "a batch reply must name the window of effect of each link by the same rule");
  }
  {
    OneLink f;
    f.window();
    f.link.control.correlation_declared = true;
    const auto reply = f.send(R"({"type":"correlation_swap","link_id":"l","kind":"iid"})");
    check(contains(reply, "\"applied_at_slot\":1"),
          "a correlation_swap reply must name the window of effect");
  }
}

// The slot of effect is a window index. A value that is not one is refused,
// not rounded.
void slot_of_effect_is_a_window_index()
{
  for (const char* slot : {"1e30", "9007199254740994", "2.5"}) {
    OneLink f;
    const auto reply = f.send(
        std::string(R"({"link_id":"l","param":"path_loss_db","value":3,"take_effect_at_slot":)") +
        slot + "}");
    check(contains(reply, "\"ok\":false"),
          "a take_effect_at_slot that is not a window index must be rejected");
    check(f.link.control.seqno.load() == 0, "a rejected slot must not change the link");
  }
  OneLink f;
  const auto reply = f.send(
      R"({"link_id":"l","param":"path_loss_db","value":3,"take_effect_at_slot":9007199254740992})");
  check(contains(reply, "\"ok\":true"), "the largest exact window index is accepted");
}

// A tap profile on a link that has no leading tdl step can never take effect.
void profile_needs_a_leading_tdl_step()
{
  OneLink f(/*leading_tdl=*/false);
  const auto profile =
      f.send(std::string(R"({"type":"profile_swap","link_id":"l",)") + kProfile + "}");
  check(contains(profile, "\"ok\":false"),
        "profile_swap on a link without a leading tdl step must be rejected");
  const auto matrix = f.send(
      std::string(R"({"type":"matrix_profile_swap","link_id":"l","nt":1,"nr":1,)") +
      R"("lanes":[{"rx_port":0,"tx_port":0,)" + kProfile + "}]}");
  check(contains(matrix, "\"ok\":false"),
        "matrix_profile_swap on a link without a leading tdl step must be rejected");
  check(f.link.control.seqno.load() == 0, "a rejected profile must not change the link");
  const auto forced = f.send(
      std::string(R"({"type":"profile_swap","link_id":"l","force":true,)") + kProfile + "}");
  check(contains(forced, "\"ok\":true"), "force keeps its meaning: the profile is stored");
}

// A fading link has a fading process for each of its configured taps, so a
// profile may not bring more taps than that.
void profile_fits_the_taps_of_a_fading_link()
{
  const auto profile_of = [](int n_taps) {
    std::string taps;
    for (int k = 0; k < n_taps; ++k) {
      taps += std::string(k == 0 ? "" : ",") + R"({"delay_samples":)" + std::to_string(k) +
              R"(,"gain_db":-3})";
    }
    return R"("taps":[)" + taps + "]";
  };
  OneLink f;
  f.link.control.fading_taps_hint = 2;
  const auto more =
      f.send(R"({"type":"profile_swap","link_id":"l",)" + profile_of(3) + "}");
  check(contains(more, "\"ok\":false"),
        "profile_swap with more taps than the fading link has must be rejected");
  const auto matrix = f.send(
      R"({"type":"matrix_profile_swap","link_id":"l","nt":1,"nr":1,)"
      R"("lanes":[{"rx_port":0,"tx_port":0,)" + profile_of(3) + "}]}");
  check(contains(matrix, "\"ok\":false"),
        "matrix_profile_swap with more taps than the fading link has must be rejected");
  check(f.link.control.seqno.load() == 0, "a rejected profile must not change the link");
  const auto forced = f.send(
      R"({"type":"profile_swap","link_id":"l","force":true,)" + profile_of(3) + "}");
  check(contains(forced, "\"ok\":false"), "force does not give the extra taps a fading process");
  const auto fits =
      f.send(R"({"type":"profile_swap","link_id":"l",)" + profile_of(2) + "}");
  check(contains(fits, "\"ok\":true"), "a profile within the link's taps is accepted");
}

// A link has one time of effect. A request that arrives while an earlier one
// is still waiting moves the earlier one, and says so.
void later_request_reports_that_it_moved_an_earlier_one()
{
  OneLink f;
  const auto first = f.send(
      R"({"link_id":"l","param":"path_loss_db","value":3,"take_effect_at_slot":100})");
  check(contains(first, "\"retimed_pending\":false"), "the first request moves nothing");
  const auto second = f.send(R"({"link_id":"l","param":"cfo_hz","value":10})");
  check(contains(second, "\"retimed_pending\":true"),
        "a request that moves a waiting update must report it");
  check(f.server.stats().updates_retimed == 1, "the server counts the moved update");
  check(f.window().values_changed, "both updates take effect together in window 0");
  check(f.link.live.path_loss_db == 3.0F && f.link.live.cfo_hz == 10.0F,
        "both values are live after window 0");
  const auto third = f.send(R"({"link_id":"l","param":"cfo_hz","value":20})");
  check(contains(third, "\"retimed_pending\":false"),
        "a request after the earlier one took effect moves nothing");
}

// One control thread commits batches that set three things of one link to the
// same number. One node thread opens windows. The node thread must see the
// three change together, and must end on the last batch.
void node_thread_sees_whole_updates()
{
  OneLink f;
  std::atomic<bool> stop{false};
  long split_values = 0;
  long split_profile = 0;
  long windows = 0;

  std::thread node([&] {
    while (!stop.load(std::memory_order_relaxed)) {
      f.window();
      ++windows;
      const auto& live = f.link.live;
      if (live.path_loss_db != live.tap0_gain_db) {
        ++split_values;
      }
      if (f.link.live_profile_active &&
          static_cast<float>(f.link.live_profile.taps[0].gain_db) != live.path_loss_db) {
        ++split_profile;
      }
    }
  });

  constexpr int kBatches = 20000;
  int last = 0;
  for (int i = 1; i <= kBatches; ++i) {
    last = -(i % 90) - 1; // inside the range of both parameters
    const std::string v = std::to_string(last);
    f.send(R"({"type":"batch_begin","id":"b"})");
    f.send(R"({"link_id":"l","param":"path_loss_db","value":)" + v + R"(,"batch_id":"b"})");
    f.send(R"({"link_id":"l","param":"tap0_gain_db","value":)" + v + R"(,"batch_id":"b"})");
    f.send(R"({"type":"profile_swap","link_id":"l","batch_id":"b","taps":[{"delay_samples":0,"gain_db":)" +
           v + "}]}");
    f.send(R"({"type":"batch_commit","id":"b"})");
  }
  stop.store(true);
  node.join();
  f.window();
  f.window();

  std::cout << "node thread opened " << windows << " windows against " << kBatches
            << " batches\n";
  check(split_values == 0, "a batch on one link must never be seen half applied (values)");
  check(split_profile == 0, "a batch on one link must never be seen half applied (profile)");
  check(f.link.live_seqno == f.link.control.seqno.load(), "the last update must be taken");
  check(f.link.live.path_loss_db == static_cast<float>(last) &&
            f.link.live.tap0_gain_db == static_cast<float>(last),
        "the node thread must end on the last batch's values");
  check(f.link.live_profile_active && f.link.live_profile.taps[0].gain_db == last,
        "the node thread must end on the last batch's profile");
}

} // namespace

int main()
{
  correlation_swap_follows_the_request_rules();
  reply_names_the_window_of_effect();
  slot_of_effect_is_a_window_index();
  profile_needs_a_leading_tdl_step();
  profile_fits_the_taps_of_a_fading_link();
  later_request_reports_that_it_moved_an_earlier_one();
  node_thread_sees_whole_updates();
  if (failures != 0) {
    std::cerr << "FAILED: " << failures << " checks\n";
    return 1;
  }
  std::cout << "test_channel_update passed\n";
  return 0;
}
