// The time of a window: where the channel state manager starts it and where it
// ends it.
//
// Every case gives a manager the sample clocks of one radio node, moves them
// the way the broker's threads do, and reads the window that begin_window
// returns. No broker runs and no samples exist: the decision needs the clocks
// only.
//
// The last case moves the clocks from two other threads while the node thread
// opens windows. Run it under ThreadSanitizer (scripts/remote/cpu-ctest.sh
// --tsan) to check that the clocks are all the threads share.

#include "ocudu_gpu_channel/channel_state.h"
#include "ocudu_gpu_channel/config.h"
#include "ocudu_gpu_channel/mutable_params.h"
#include "ocudu_gpu_channel/physical_link.h"
#include "ocudu_gpu_channel/processing.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* message)
{
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
    ++failures;
  }
}

constexpr std::size_t kLongest = 1000;
constexpr std::uint64_t kLead = 1000;

// One radio node "rx" with two sources and one RX port, and a manager that
// holds its clocks. The node has one lane from each source.
struct OneNode {
  ocg::ChannelStateManager state;
  ocg::ModelConfig model;
  ocg::SampleClock arrival_a{0};
  ocg::SampleClock arrival_b{0};
  ocg::SampleClock delivery{0};
  std::vector<ocg::SuperpositionInput> inputs;

  OneNode()
  {
    state.configure_updates({.logger = [](std::string_view) {}, .warmup_cap_slots = 0});
    inputs = {{.link_key = "a>rx", .model = &model}, {.link_key = "b>rx", .model = &model}};
    // Register the lanes the way a backend does when it is prepared, so that a
    // channel update finds its link before the node's first window.
    for (const auto& input : inputs) {
      ocg::ChannelStateManager::load_lane(
          state.register_lane(input.link_key, input.link_key, 0, 1),
          ocg::populate_mutable_params_from_yaml(model, /*reference_power=*/0.0, /*sample_rate_hz=*/0),
          model, /*rx_port=*/0, /*fixed_matrix=*/false);
    }
    state.register_node("rx");
    ocg::NodeClocks clocks;
    clocks.longest_window = kLongest;
    clocks.arrival = {&arrival_a, &arrival_b};
    clocks.delivery = {{&delivery, kLead}};
    state.set_node_clocks("rx", std::move(clocks));
  }

  ocg::ChannelWindow& begin() { return state.begin_window("rx", inputs, 1); }
  std::uint64_t node_time() const { return state.node_clock("rx").load(); }
  std::uint64_t link_time(const std::string& key) { return state.link(key).clock.slot_start_samples; }
  std::uint64_t link_windows(const std::string& key) { return state.link(key).next_slot; }
};

// The window ends at the earliest of its three kinds of limit.
void window_ends_at_the_earliest_clock()
{
  OneNode f;
  // Both sources have arrived past one longest window: the batch limits it.
  f.arrival_a.store(5000);
  f.arrival_b.store(4000);
  ocg::ChannelWindow& first = f.begin();
  check(first.start == 0 && first.length == kLongest, "the longest window must limit the first window");
  f.state.complete_window(first);
  check(f.node_time() == kLongest, "completing a window must raise the node clock by its length");

  // The radio has taken nothing, so the node is one lead ahead: no room.
  ocg::ChannelWindow& held = f.begin();
  check(held.length == 0 && held.waits_for_delivery, "a full run-ahead must hold the window for delivery");

  // The radio takes 300 samples: the delivery clock limits the window.
  f.delivery.store(300);
  ocg::ChannelWindow& second = f.begin();
  check(second.start == kLongest && second.length == 300, "the delivery clock must limit the window");
  f.state.complete_window(second);

  // The radio takes everything. Source b has arrived only up to 1450.
  f.delivery.store(1300);
  f.arrival_b.store(1450);
  ocg::ChannelWindow& third = f.begin();
  check(third.start == 1300 && third.length == 150, "the earliest arrival clock must limit the window");
  f.state.complete_window(third);
  check(f.node_time() == 1450, "the node clock must stand at the end of the last window");
}

// A window that the clocks leave no time for is not a window: it takes no
// channel update, counts no window, and moves no clock.
void held_window_changes_nothing()
{
  OneNode f;
  f.arrival_a.store(400);
  // Source b has sent nothing yet.
  ocg::ChannelWindow& held = f.begin();
  check(held.length == 0 && !held.waits_for_delivery, "a source with no samples must hold the window for arrival");
  check(f.node_time() == 0, "a held window must not move the node clock");
  check(f.link_windows("a>rx") == 0 && f.link_windows("b>rx") == 0,
        "a held window must not count as a window of its links");

  // A channel update arrives while the node waits. It names window 0, and
  // window 0 is the one that opens after the wait.
  const std::string reply =
      f.state.handle_update(R"({"link_id":"a>rx","param":"path_loss_db","value":3})");
  check(reply.find("\"applied_at_slot\":0") != std::string::npos,
        "an update that arrives during the wait must name the window that follows the wait");
  for (int i = 0; i != 3; ++i) {
    check(f.begin().length == 0, "the window must stay held while the source has not arrived");
  }
  check(f.link_windows("a>rx") == 0, "repeated held windows must not count as windows");

  f.arrival_b.store(250);
  ocg::ChannelWindow& opened = f.begin();
  check(opened.start == 0 && opened.length == 250, "the window must open at the node clock once samples arrive");
  check(opened.links.size() == 2 && opened.links[0].outcome.values_changed,
        "the window that opens after the wait must take the update that arrived during it");
  check(f.link_windows("a>rx") == 1 && f.link_windows("b>rx") == 1, "an open window counts once per link");
  f.state.complete_window(opened);
}

// The node clock and the clock of every link into the node are one time.
void node_and_link_clocks_stay_equal()
{
  OneNode f;
  std::uint64_t total = 0;
  for (std::uint64_t step : {7ULL, 993ULL, 1ULL, 1000ULL, 512ULL}) {
    f.arrival_a.fetch_add(step);
    f.arrival_b.fetch_add(step);
    f.delivery.store(total); // the radio has taken every earlier window
    ocg::ChannelWindow& window = f.begin();
    check(window.start == total && window.length == step, "a window must cover exactly what arrived");
    f.state.complete_window(window);
    total += step;
    check(f.node_time() == total && f.link_time("a>rx") == total && f.link_time("b>rx") == total,
          "the node clock and both link clocks must be equal after every window");
  }
}

// A node clock past a source's arrival clock means that samples were read that
// never arrived. That is an error, not a wait.
void node_clock_past_arrival_is_an_error()
{
  OneNode f;
  f.arrival_a.store(600);
  f.arrival_b.store(600);
  ocg::ChannelWindow& window = f.begin();
  f.state.complete_window(window);
  f.delivery.store(600);
  f.arrival_b.store(500); // an arrival clock never falls; this one is made to
  bool threw = false;
  try {
    f.begin();
  } catch (const std::runtime_error&) {
    threw = true;
  }
  check(threw, "an arrival clock behind the node clock must be reported");
}

// A node is timed by clocks, or its caller holds the samples and gives their
// count. Each way refuses the other's call. A manager times one run.
void the_two_ways_to_time_a_node_do_not_mix()
{
  {
    OneNode f;
    bool threw = false;
    try {
      f.state.begin_window("rx", f.inputs, 1, 100);
    } catch (const std::logic_error&) {
      threw = true;
    }
    check(threw, "a node with clocks must refuse a window whose length the caller gives");
  }
  {
    ocg::ChannelStateManager state;
    ocg::ModelConfig model;
    const std::vector<ocg::SuperpositionInput> inputs = {{.link_key = "a>rx", .model = &model}};
    bool threw = false;
    try {
      state.begin_window("rx", inputs, 1);
    } catch (const std::logic_error&) {
      threw = true;
    }
    check(threw, "a node without clocks must refuse a window that is decided from clocks");

    ocg::ChannelWindow& window = state.begin_window("rx", inputs, 1, 100);
    check(window.start == 0 && window.length == 100, "a caller that holds the samples gives the length");
    state.complete_window(window);
    check(state.node_clock("rx").load() == 100 && state.link("a>rx").clock.slot_start_samples == 100,
          "such a window moves the node clock and the link clock too");

    ocg::SampleClock arrival{0};
    ocg::NodeClocks clocks;
    clocks.longest_window = kLongest;
    clocks.arrival = {&arrival};
    threw = false;
    try {
      state.set_node_clocks("rx", std::move(clocks));
    } catch (const std::logic_error&) {
      threw = true;
    }
    check(threw, "a node that has had a window must refuse clocks: a manager times one run");
  }
}

// Two threads raise the arrival and delivery clocks the way a puller and a REP
// worker do, while the node thread opens and completes windows. Every sample
// must be covered once, in order, and no window may pass a clock.
void windows_follow_clocks_that_move_on_other_threads()
{
  OneNode f;
  constexpr std::uint64_t kTotal = 200000;
  std::atomic<bool> stop{false};

  // The source threads send chunks that no longest window is a multiple of.
  std::thread source([&] {
    std::uint64_t sent = 0;
    while (sent < kTotal) {
      const std::uint64_t chunk = std::min<std::uint64_t>(137, kTotal - sent);
      sent += chunk;
      f.arrival_a.store(sent);
      f.arrival_b.store(sent);
    }
  });
  // The radio takes what the node has produced, up to the node clock.
  std::thread radio([&] {
    while (!stop.load()) {
      f.delivery.store(f.state.node_clock("rx").load());
    }
  });

  std::uint64_t covered = 0;
  std::uint64_t windows = 0;
  bool in_order = true;
  bool within_clocks = true;
  while (covered < kTotal) {
    ocg::ChannelWindow& window = f.begin();
    if (window.length == 0) {
      continue;
    }
    in_order = in_order && window.start == covered;
    const std::uint64_t end = window.start + window.length;
    within_clocks = within_clocks && end <= f.arrival_a.load() && end <= f.arrival_b.load() &&
                    window.length <= kLongest;
    f.state.complete_window(window);
    covered = end;
    ++windows;
  }
  stop.store(true);
  source.join();
  radio.join();
  std::cout << "node thread opened " << windows << " windows over " << kTotal << " samples\n";
  check(in_order, "every window must start where the last one ended");
  check(within_clocks, "no window may pass an arrival clock or the longest window");
  check(covered == kTotal && f.node_time() == kTotal, "the windows must cover every sample once");
  check(f.link_time("a>rx") == kTotal && f.link_time("b>rx") == kTotal,
        "the link clocks must end at the node clock");
}

} // namespace

int main()
{
  window_ends_at_the_earliest_clock();
  held_window_changes_nothing();
  node_and_link_clocks_stay_equal();
  node_clock_past_arrival_is_an_error();
  the_two_ways_to_time_a_node_do_not_mix();
  windows_follow_clocks_that_move_on_other_threads();
  if (failures != 0) {
    std::cerr << "FAILED: " << failures << " checks\n";
    return 1;
  }
  std::cout << "test_window_time passed\n";
  return 0;
}
