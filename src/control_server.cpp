#include "ocudu_gpu_channel/control_server.h"
#include "ocudu_gpu_channel/correlation.h"

#include <zmq.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace ocg {

namespace {

// ────────────────────────────────────────────────────────────────────────
// Minimal JSON parser/encoder. v1 needed flat objects with string/number/
// bool values; v2 extended with nested objects + arrays for the
// profile_swap message shape (taps array + fading sub-config). Escapes
// supported: \", \\, \n. Unicode escapes unsupported — adequate for the
// control message shapes we own; if v3 wants richer payloads, swap to a
// real library.
// ────────────────────────────────────────────────────────────────────────

struct JsonValue {
  enum class Kind { String, Number, Bool, Object, Array };
  Kind kind = Kind::String;
  std::string s;
  double n = 0.0;
  bool b = false;
  std::unordered_map<std::string, JsonValue> obj;  // when kind == Object
  std::vector<JsonValue> arr;                       // when kind == Array
};

class JsonParseError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

class JsonReader {
public:
  explicit JsonReader(std::string_view src) : src_(src) {}

  std::unordered_map<std::string, JsonValue> read_flat_object()
  {
    skip_ws();
    expect('{');
    std::unordered_map<std::string, JsonValue> out;
    skip_ws();
    if (peek() == '}') { ++i_; return out; }
    while (true) {
      skip_ws();
      const std::string key = read_string();
      skip_ws();
      expect(':');
      skip_ws();
      out.emplace(key, read_value());
      skip_ws();
      const char c = take();
      if (c == ',') continue;
      if (c == '}') return out;
      throw JsonParseError("expected ',' or '}' between fields");
    }
  }

private:
  std::string_view src_;
  std::size_t i_ = 0;

  char peek() const
  {
    if (i_ >= src_.size()) throw JsonParseError("unexpected end of input");
    return src_[i_];
  }

  char take()
  {
    if (i_ >= src_.size()) throw JsonParseError("unexpected end of input");
    return src_[i_++];
  }

  void expect(char c)
  {
    if (take() != c) {
      throw JsonParseError(std::string("expected '") + c + "'");
    }
  }

  void skip_ws()
  {
    while (i_ < src_.size()) {
      const char c = src_[i_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++i_;
      else break;
    }
  }

  std::string read_string()
  {
    expect('"');
    std::string out;
    while (true) {
      const char c = take();
      if (c == '"') return out;
      if (c == '\\') {
        const char e = take();
        if (e == '"') out.push_back('"');
        else if (e == '\\') out.push_back('\\');
        else if (e == 'n') out.push_back('\n');
        else throw JsonParseError("unsupported escape");
      } else {
        out.push_back(c);
      }
    }
  }

  JsonValue read_value()
  {
    skip_ws();
    JsonValue v;
    if (peek() == '"') {
      v.kind = JsonValue::Kind::String;
      v.s = read_string();
      return v;
    }
    if (peek() == '{') {
      v.kind = JsonValue::Kind::Object;
      v.obj = read_flat_object();   // recursive — nested objects allowed
      return v;
    }
    if (peek() == '[') {
      v.kind = JsonValue::Kind::Array;
      ++i_;                          // consume '['
      skip_ws();
      if (peek() == ']') { ++i_; return v; }
      while (true) {
        skip_ws();
        v.arr.push_back(read_value());
        skip_ws();
        const char c = take();
        if (c == ',') continue;
        if (c == ']') return v;
        throw JsonParseError("expected ',' or ']' in array");
      }
    }
    // bool
    if (src_.compare(i_, 4, "true") == 0) {
      i_ += 4; v.kind = JsonValue::Kind::Bool; v.b = true; return v;
    }
    if (src_.compare(i_, 5, "false") == 0) {
      i_ += 5; v.kind = JsonValue::Kind::Bool; v.b = false; return v;
    }
    // number
    v.kind = JsonValue::Kind::Number;
    const std::size_t start = i_;
    if (peek() == '-' || peek() == '+') ++i_;
    while (i_ < src_.size()) {
      const char c = src_[i_];
      const bool is_num = (c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-';
      if (!is_num) break;
      ++i_;
    }
    if (i_ == start) throw JsonParseError("expected value");
    try {
      v.n = std::stod(std::string(src_.substr(start, i_ - start)));
    } catch (...) {
      throw JsonParseError("invalid number");
    }
    return v;
  }
};

std::string json_escape(const std::string& s)
{
  std::string out;
  out.reserve(s.size() + 2);
  for (char c : s) {
    if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
    else if (c == '\n') { out += "\\n"; }
    else out.push_back(c);
  }
  return out;
}

std::string format_double(double v)
{
  std::ostringstream o;
  o.precision(15);
  o << v;
  return o.str();
}

// ────────────────────────────────────────────────────────────────────────
// Param whitelist + range validation (decision #2 in the plan).
// ────────────────────────────────────────────────────────────────────────

struct ParamSpec {
  const char* name;
  double min;
  double max;
  float MutableParams::* field;
};

constexpr ParamSpec kParamSpecs[] = {
  // name                  min        max                      field
  {"path_loss_db",        -200.0,     50.0,                    &MutableParams::path_loss_db},
  {"awgn_snr_db",          -30.0,    120.0,                    &MutableParams::awgn_snr_db},
  {"los_k_db",             -30.0,     40.0,                    &MutableParams::los_k_db},
  {"cfo_hz",            -50000.0,  50000.0,                    &MutableParams::cfo_hz},
  {"tap0_delay_samples",     0.0,  kMaxProfileDelaySamples,    &MutableParams::tap0_delay_samples},
  {"tap0_gain_db",        -100.0,     20.0,                    &MutableParams::tap0_gain_db},
  {"tap0_phase_rad",      -3.1415926535897932,
                           3.1415926535897932,                 &MutableParams::tap0_phase_rad},
};

const ParamSpec* find_param_spec(const std::string& name)
{
  for (const auto& spec : kParamSpecs) {
    if (name == spec.name) return &spec;
  }
  return nullptr;
}

// Default log sink: one line to std::cout per applied update or rejection.
// Matches the existing broker convention (k=v on a single line), not the
// JSON shape the plan originally sketched — the plan was updated to follow
// the codebase. Strings with whitespace are quoted to keep the line
// awk-parseable.
void default_logger(std::string_view line)
{
  std::cout << line << '\n';
}

std::string make_error_reply(const std::string& msg)
{
  return std::string("{\"ok\":false,\"error\":\"") + json_escape(msg) + "\"}";
}

// The fields every applied update reports, without the surrounding braces.
// `applied_at_slot` and `retimed_pending` are described at LinkUpdateResult.
//
// A tap profile clears the delay lines, and the link's output is usable again
// one window later at the earliest. `warmup_until_slot` is that estimate, so a
// caller knows roughly when warmup ends without reading the log. The exact end
// is in the event=control_warmup_begin log line and in telemetry.
std::string update_reply_fields(const LinkUpdateResult& result, bool clears_delay_lines)
{
  std::string out = "\"seqno\":" + std::to_string(result.seqno) +
                    ",\"applied_at_slot\":" + std::to_string(result.applied_at_slot) +
                    ",\"retimed_pending\":" + (result.retimed_pending ? "true" : "false");
  if (clears_delay_lines) {
    out += ",\"warmup_until_slot\":" + std::to_string(result.applied_at_slot + 1);
  }
  return out;
}

std::string make_update_reply(const LinkUpdateResult& result, bool clears_delay_lines)
{
  return "{\"ok\":true," + update_reply_fields(result, clears_delay_lines) + "}";
}

}  // namespace

// ────────────────────────────────────────────────────────────────────────
// ControlServer
// ────────────────────────────────────────────────────────────────────────

ControlServer::ControlServer(ControlServerConfig config, LinkMap link_map)
    : config_(std::move(config)), link_map_(std::move(link_map))
{
  if (!config_.logger) {
    config_.logger = default_logger;
  }
}

ControlServer::~ControlServer()
{
  stop();
}

void ControlServer::start()
{
  if (running_.exchange(true)) return;
  stop_requested_.store(false, std::memory_order_relaxed);
  thread_ = std::thread([this] { run_loop(); });

  // v3.0 TM2: spin up the telemetry-publisher thread iff an endpoint
  // is configured. Independent of the REP loop; can be disabled
  // without affecting control-plane functionality.
  if (!config_.telemetry_endpoint.empty() && !telemetry_running_.exchange(true)) {
    telemetry_thread_ = std::thread([this] { run_telemetry_loop(); });
  }
}

void ControlServer::stop()
{
  if (!running_.exchange(false)) return;
  stop_requested_.store(true, std::memory_order_relaxed);
  if (thread_.joinable()) thread_.join();

  if (telemetry_running_.exchange(false)) {
    if (telemetry_thread_.joinable()) telemetry_thread_.join();
  }
}

ControlServer::Stats ControlServer::stats() const
{
  Stats s;
  s.msgs_received     = msgs_received_.load(std::memory_order_relaxed);
  s.updates_applied   = updates_applied_.load(std::memory_order_relaxed);
  s.updates_rejected  = updates_rejected_.load(std::memory_order_relaxed);
  s.updates_retimed   = updates_retimed_.load(std::memory_order_relaxed);
  s.batches_committed = batches_committed_.load(std::memory_order_relaxed);
  s.batches_aborted   = batches_aborted_.load(std::memory_order_relaxed);
  s.telemetry_frames  = telemetry_frames_.load(std::memory_order_relaxed);
  s.telemetry_drops   = telemetry_drops_.load(std::memory_order_relaxed);
  // v3.1: aggregate the per-link force_inert_warnings counter across
  // the whole link_map. Link-map structure is immutable after
  // construction so this iteration is safe without locking.
  std::uint64_t inert = 0;
  for (const auto& [_, ctl] : link_map_) {
    if (ctl != nullptr) {
      inert += ctl->force_inert_warnings.load(std::memory_order_relaxed);
    }
  }
  s.force_inert_warnings = inert;
  return s;
}

// ────────────────────────────────────────────────────────────────────────
// Request helpers: message-type dispatch and field parsing.
// ────────────────────────────────────────────────────────────────────────

namespace {

const char* json_kind_name(JsonValue::Kind k)
{
  switch (k) {
    case JsonValue::Kind::String: return "string";
    case JsonValue::Kind::Number: return "number";
    case JsonValue::Kind::Bool:   return "bool";
    case JsonValue::Kind::Object: return "object";
    case JsonValue::Kind::Array:  return "array";
  }
  return "?";
}

// Extract a numeric field from a JSON object with a default. Returns the
// fallback when the key is absent. Throws if present with the wrong type.
double get_number(const std::unordered_map<std::string, JsonValue>& o,
                  const char* key, double fallback)
{
  auto it = o.find(key);
  if (it == o.end()) return fallback;
  if (it->second.kind != JsonValue::Kind::Number) {
    throw JsonParseError(std::string("field '") + key + "' must be a number, got "
                         + json_kind_name(it->second.kind));
  }
  return it->second.n;
}

bool get_bool(const std::unordered_map<std::string, JsonValue>& o,
              const char* key, bool fallback)
{
  auto it = o.find(key);
  if (it == o.end()) return fallback;
  if (it->second.kind != JsonValue::Kind::Bool) {
    throw JsonParseError(std::string("field '") + key + "' must be a bool, got "
                         + json_kind_name(it->second.kind));
  }
  return it->second.b;
}

std::string get_string(const std::unordered_map<std::string, JsonValue>& o,
                       const char* key, const std::string& fallback)
{
  auto it = o.find(key);
  if (it == o.end()) return fallback;
  if (it->second.kind != JsonValue::Kind::String) {
    throw JsonParseError(std::string("field '") + key + "' must be a string");
  }
  return it->second.s;
}

// Per-message context: bundles the ControlServer state the helpers need
// so they can live as free functions in the anonymous namespace (avoiding
// header changes / JsonValue leak).
struct HandlerContext {
  const ControlServer::LinkMap& link_map;
  std::atomic<std::uint64_t>&   updates_applied;
  std::atomic<std::uint64_t>&   updates_rejected;
  std::atomic<std::uint64_t>&   updates_retimed;
  std::atomic<std::uint64_t>&   batches_committed;
  std::atomic<std::uint64_t>&   batches_aborted;
  const std::function<void(std::string_view)>& logger;
  // v2.3: control-thread-owned batch staging map. Pointer (not ref) so
  // the lookup helpers can be const-friendly.
  std::unordered_map<std::string, ControlServer::StagedBatch>* open_batches;
  // v2.2 follow-on: warmup-cap-slots (0 = disabled).
  int warmup_cap_slots = 0;
  // Data-plane implementation selected by the broker (cuda/cpu/unknown).
  const std::string& backend_name;
};

std::string emit_rejection(HandlerContext& ctx, const std::string& reason)
{
  ctx.updates_rejected.fetch_add(1, std::memory_order_relaxed);
  if (ctx.logger) {
    ctx.logger(std::string("event=control_error reason=\"") + reason + "\"");
  }
  return make_error_reply(reason);
}

// v2.3 helper: resolve the optional batch_id field. Returns:
//   * nullptr — field absent → caller applies immediately.
//   * non-null pointer → field present + batch exists → caller stages.
// Or emits a rejection and returns std::nullopt-shaped via the bool flag.
//
// `rejected_reply` is filled when the routine emits a rejection (batch_id
// references an unopened batch). Caller propagates that string to the
// client.
ControlServer::StagedBatch* resolve_optional_batch(
    HandlerContext& ctx,
    const std::unordered_map<std::string, JsonValue>& fields,
    std::string* rejected_reply)
{
  auto it_batch = fields.find("batch_id");
  if (it_batch == fields.end()) return nullptr;
  if (it_batch->second.kind != JsonValue::Kind::String) {
    *rejected_reply = emit_rejection(ctx, "batch_id must be a string");
    return reinterpret_cast<ControlServer::StagedBatch*>(-1);   // sentinel for "rejected"
  }
  const std::string& bid = it_batch->second.s;
  if (bid.empty()) {
    *rejected_reply = emit_rejection(ctx, "batch_id must be non-empty when present");
    return reinterpret_cast<ControlServer::StagedBatch*>(-1);
  }
  if (!ctx.open_batches) {
    *rejected_reply = emit_rejection(ctx, "internal: batch staging unavailable");
    return reinterpret_cast<ControlServer::StagedBatch*>(-1);
  }
  auto it = ctx.open_batches->find(bid);
  if (it == ctx.open_batches->end()) {
    *rejected_reply = emit_rejection(ctx, "unknown batch_id: " + bid);
    return reinterpret_cast<ControlServer::StagedBatch*>(-1);
  }
  return &it->second;
}

// Reads the optional take_effect_at_slot field. 0, the value when the field is
// absent, means the next window. Returns false and fills `rejected_reply` when
// the field is not a window index: a whole number from 0 to 2^53, the range in
// which a JSON number is exact.
bool read_take_effect_at_slot(HandlerContext& ctx,
                              const std::unordered_map<std::string, JsonValue>& fields,
                              const std::string& prefix, std::uint64_t& slot,
                              std::string& rejected_reply)
{
  double value = 0.0;
  try {
    value = get_number(fields, "take_effect_at_slot", 0.0);
  } catch (const std::exception& e) {
    rejected_reply = emit_rejection(ctx, e.what());
    return false;
  }
  if (value < 0.0) {
    rejected_reply = emit_rejection(ctx, prefix + "take_effect_at_slot must be >= 0");
    return false;
  }
  constexpr double kLargestExactSlot = 9007199254740992.0; // 2^53
  if (!(value <= kLargestExactSlot) || value != std::floor(value)) {
    rejected_reply = emit_rejection(
        ctx, prefix + "take_effect_at_slot must be a whole number of at most 2^53");
    return false;
  }
  slot = static_cast<std::uint64_t>(value);
  return true;
}

// Counts one update that update_link() applied.
void count_applied(HandlerContext& ctx, const LinkUpdateResult& result)
{
  ctx.updates_applied.fetch_add(1, std::memory_order_relaxed);
  if (result.retimed_pending) {
    ctx.updates_retimed.fetch_add(1, std::memory_order_relaxed);
  }
}

std::string handle_scalar_update(
    HandlerContext& ctx,
    const std::unordered_map<std::string, JsonValue>& fields)
{
  auto it_link  = fields.find("link_id");
  auto it_param = fields.find("param");
  auto it_value = fields.find("value");
  if (it_link == fields.end() || it_param == fields.end() || it_value == fields.end()) {
    return emit_rejection(ctx, "missing required field (need link_id, param, value)");
  }
  if (it_link->second.kind != JsonValue::Kind::String ||
      it_param->second.kind != JsonValue::Kind::String ||
      it_value->second.kind != JsonValue::Kind::Number) {
    return emit_rejection(ctx, "type error: link_id/param must be strings, value must be a number");
  }

  const std::string& link_id = it_link->second.s;
  const std::string& param   = it_param->second.s;
  const double value         = it_value->second.n;

  auto it_ctl = ctx.link_map.find(link_id);
  if (it_ctl == ctx.link_map.end() || it_ctl->second == nullptr) {
    return emit_rejection(ctx, "unknown link_id: " + link_id);
  }

  // M4.5: tap-scope params on a fixed_mimo link would overwrite the folded
  // matrix coefficients of every lane with one number.
  if (it_ctl->second->fixed_mimo_declared && param.rfind("tap0_", 0) == 0) {
    return emit_rejection(ctx,
        "link " + link_id + " declares fixed_mimo, whose per-lane tap weights carry the "
        "matrix; a tap-scope update would erase it (scalar params like path_loss_db are fine)");
  }

  // The CUDA backend stages this link's lanes on the host from the configured
  // taps, so a tap value sent here would change no output.
  if (!it_ctl->second->taps_updatable && (param.rfind("tap0_", 0) == 0 || param == "los_k_db")) {
    return emit_rejection(ctx,
        "link " + link_id + " is staged on the host, which reads the configured taps; " +
        param + " cannot take effect on it");
  }

  const ParamSpec* spec = find_param_spec(param);
  if (spec == nullptr) {
    return emit_rejection(ctx, "unknown param: " + param);
  }
  if (!std::isfinite(value) || value < spec->min || value > spec->max) {
    return emit_rejection(ctx,
        "param '" + param + "' value " + format_double(value) + " out of range ["
        + format_double(spec->min) + ", " + format_double(spec->max) + "]");
  }

  std::uint64_t take_effect = 0;
  std::string slot_rejection;
  if (!read_take_effect_at_slot(ctx, fields, "", take_effect, slot_rejection)) {
    return slot_rejection;
  }

  // v2.3: optional batch_id. If present + batch open, stage the op
  // instead of applying immediately. The commit's take_effect_at_slot
  // (set on batch_commit) overrides any take_effect_at_slot inside the
  // staged scalar message.
  std::string maybe_reject;
  ControlServer::StagedBatch* target = resolve_optional_batch(ctx, fields, &maybe_reject);
  if (target == reinterpret_cast<ControlServer::StagedBatch*>(-1)) {
    return maybe_reject;
  }
  if (target != nullptr) {
    ControlServer::StagedOp op;
    op.kind    = ControlServer::StagedOp::Kind::Scalar;
    op.link_id = link_id;
    op.param   = param;
    op.value   = value;
    target->ops.push_back(std::move(op));
    ctx.updates_applied.fetch_add(1, std::memory_order_relaxed);
    if (ctx.logger) {
      std::ostringstream o;
      o << "event=control_update link_id=" << link_id
        << " param=" << param
        << " value=" << format_double(value)
        << " staged_in_batch";
      ctx.logger(o.str());
    }
    // REP doesn't carry seqno yet (no apply) — return a minimal ack.
    return std::string("{\"ok\":true,\"staged\":true}");
  }

  float old_value = 0.0F;
  const LinkUpdateResult result =
      update_link(*it_ctl->second, take_effect, [&](LinkUpdate& update) {
        old_value = update.values.*(spec->field);
        update.values.*(spec->field) = static_cast<float>(value);
      });
  count_applied(ctx, result);

  if (ctx.logger) {
    std::ostringstream o;
    o << "event=control_update link_id=" << link_id
      << " param=" << param
      << " old=" << format_double(old_value)
      << " new=" << format_double(value)
      << " seqno=" << result.seqno
      << " take_effect_at_slot=" << take_effect;
    ctx.logger(o.str());
  }
  return make_update_reply(result, /*clears_delay_lines=*/false);
}

// M4.4: replace a link's spatial correlation at a slot boundary.
//
// Its own message type rather than an extension of profile_swap, because the
// two differ in a way that matters: a tap layout has cross-slot state (the
// delay line) and needs a warmup window, while a correlation is a linear map
// applied to freshly generated grids and needs none. Folding them together
// would put a needless warmup on every R change and blur why one exists.
//
// The factorisation happens HERE, on the control thread, while the REQ is being
// validated. The serve path only copies the factor. Non-PSD is rejected by the
// same routine validate_config uses, so a matrix the loader would refuse cannot
// enter through the control plane.
std::string handle_correlation_swap(
    HandlerContext& ctx,
    const std::unordered_map<std::string, JsonValue>& fields)
{
  auto it_link = fields.find("link_id");
  if (it_link == fields.end() || it_link->second.kind != JsonValue::Kind::String) {
    return emit_rejection(ctx, "correlation_swap: missing or non-string link_id");
  }
  const std::string& link_id = it_link->second.s;
  auto it_ctl = ctx.link_map.find(link_id);
  if (it_ctl == ctx.link_map.end() || it_ctl->second == nullptr) {
    return emit_rejection(ctx, "unknown link_id: " + link_id);
  }
  BrokerLinkControl& ctl = *it_ctl->second;

  if (!ctl.correlation_declared) {
    return emit_rejection(ctx,
        "correlation_swap: link " + link_id +
        " declared no spatial_correlation block, so it is not runtime-correlatable "
        "(declare `spatial_correlation: {kind: iid}` to opt in)");
  }

  std::string kind = "kronecker";
  try {
    kind = get_string(fields, "kind", "kronecker");
  } catch (const std::exception& e) {
    return emit_rejection(ctx, e.what());
  }
  if (kind != "kronecker" && kind != "iid") {
    return emit_rejection(ctx, "correlation_swap: kind must be 'iid' or 'kronecker'");
  }

  SpatialCorrelationConfig correlation;
  correlation.declared = true;
  correlation.kind = kind == "iid" ? SpatialCorrelationKind::Iid
                                   : SpatialCorrelationKind::Kronecker;

  const auto read_side = [&](const char* name, std::vector<CorrelationEntry>& out,
                             int dim, std::string& error) {
    auto it = fields.find(name);
    if (it == fields.end()) {
      return true; // omitted side means identity
    }
    if (it->second.kind != JsonValue::Kind::Array) {
      error = std::string("correlation_swap: '") + name + "' must be an array";
      return false;
    }
    for (const auto& entry : it->second.arr) {
      if (entry.kind != JsonValue::Kind::Object) {
        error = std::string("correlation_swap: '") + name + "' entries must be objects";
        return false;
      }
      CorrelationEntry e;
      try {
        e.i = static_cast<int>(get_number(entry.obj, "i", -1.0));
        e.j = static_cast<int>(get_number(entry.obj, "j", -1.0));
        e.re = get_number(entry.obj, "re", 0.0);
        e.im = get_number(entry.obj, "im", 0.0);
      } catch (const std::exception& ex) {
        error = std::string("correlation_swap: ") + name + ": " + ex.what();
        return false;
      }
      // Same shape rule as the YAML: upper triangle only, so a non-Hermitian
      // or non-unit-diagonal matrix cannot be expressed.
      if (e.i < 0 || e.j <= e.i || e.j >= dim) {
        error = std::string("correlation_swap: '") + name + "' entry (" +
                std::to_string(e.i) + ", " + std::to_string(e.j) +
                ") must satisfy 0 <= i < j < " + std::to_string(dim);
        return false;
      }
      if (std::sqrt(e.re * e.re + e.im * e.im) > 1.0 + 1e-12) {
        error = std::string("correlation_swap: '") + name +
                "' entry magnitude above 1 is not a correlation";
        return false;
      }
      out.push_back(e);
    }
    return true;
  };

  std::string error;
  if (!read_side("rx", correlation.rx, ctl.nr_hint, error) ||
      !read_side("tx", correlation.tx, ctl.nt_hint, error)) {
    return emit_rejection(ctx, error);
  }

  CorrelationShadow staged;
  if (correlation.kind == SpatialCorrelationKind::Iid) {
    if (!correlation.rx.empty() || !correlation.tx.empty()) {
      return emit_rejection(ctx, "correlation_swap: kind: iid takes no entries");
    }
    staged.lanes = 0; // back to independent lanes
  } else {
    std::vector<CplxD> mixing;
    if (!lane_mixing_matrix(correlation, ctl.nt_hint, ctl.nr_hint, mixing, error)) {
      return emit_rejection(ctx, "correlation_swap: " + error);
    }
    const int lanes = ctl.nt_hint * ctl.nr_hint;
    if (lanes > kMaxCorrelatedLanes) {
      return emit_rejection(ctx, "correlation_swap: link has more lanes than the cap");
    }
    staged.lanes = lanes;
    for (std::size_t k = 0; k != mixing.size(); ++k) {
      staged.mixing_re[k] = static_cast<float>(mixing[k].real());
      staged.mixing_im[k] = static_cast<float>(mixing[k].imag());
    }
  }

  std::uint64_t take_effect = 0;
  std::string slot_rejection;
  if (!read_take_effect_at_slot(ctx, fields, "correlation_swap: ", take_effect, slot_rejection)) {
    return slot_rejection;
  }

  std::string maybe_reject;
  ControlServer::StagedBatch* target = resolve_optional_batch(ctx, fields, &maybe_reject);
  if (target == reinterpret_cast<ControlServer::StagedBatch*>(-1)) {
    return maybe_reject;
  }
  if (target != nullptr) {
    ControlServer::StagedOp op;
    op.kind = ControlServer::StagedOp::Kind::CorrelationSwap;
    op.link_id = link_id;
    op.correlation = staged;
    target->ops.push_back(std::move(op));
    ctx.updates_applied.fetch_add(1, std::memory_order_relaxed);
    return "{\"ok\":true,\"staged\":true}";
  }

  const LinkUpdateResult result = update_link(
      ctl, take_effect, [&](LinkUpdate& update) { update.set_correlation(staged); });
  count_applied(ctx, result);

  if (ctx.logger) {
    std::ostringstream o;
    o << "event=control_update link_id=" << link_id << " param=correlation_swap kind=" << kind
      << " lanes=" << staged.lanes << " seqno=" << result.seqno
      << " take_effect_at_slot=" << take_effect;
    ctx.logger(o.str());
  }
  return make_update_reply(result, /*clears_delay_lines=*/false);
}

std::string handle_profile_swap(
    HandlerContext& ctx,
    const std::unordered_map<std::string, JsonValue>& fields)
{
  auto it_link = fields.find("link_id");
  if (it_link == fields.end() || it_link->second.kind != JsonValue::Kind::String) {
    return emit_rejection(ctx, "profile_swap: missing or non-string link_id");
  }
  const std::string& link_id = it_link->second.s;
  auto it_ctl = ctx.link_map.find(link_id);
  if (it_ctl == ctx.link_map.end() || it_ctl->second == nullptr) {
    return emit_rejection(ctx, "unknown link_id: " + link_id);
  }

  // M4.5: a profile swap replaces every tap, including the folded fixed_mimo
  // coefficients -- for the whole link at once.
  if (it_ctl->second->fixed_mimo_declared) {
    return emit_rejection(ctx,
        "profile_swap: link " + link_id + " declares fixed_mimo, whose per-lane tap "
        "weights carry the matrix; replacing the tap layout would erase it");
  }

  // v2.2 follow-on: warmup-cap check. Reject if the prospective
  // warmup span exceeds the configured cap. Uses per-link hints the
  // backend wrote at prepare() time. Skipped when cap is 0 (disabled)
  // or when the link has no leading tdl (warmup never fires).
  if (ctx.warmup_cap_slots > 0) {
    const BrokerLinkControl& ctl = *it_ctl->second;
    if (ctl.dl_size_samples_hint > 0 && ctl.slot_count_hint > 0) {
      const int warmup_span = (ctl.dl_size_samples_hint + ctl.slot_count_hint - 1)
                              / ctl.slot_count_hint;
      if (warmup_span > ctx.warmup_cap_slots) {
        return emit_rejection(ctx,
            "profile_swap: warmup span " + std::to_string(warmup_span) +
            " slots exceeds --control-warmup-cap-slots " +
            std::to_string(ctx.warmup_cap_slots) +
            " (dl_size=" + std::to_string(ctl.dl_size_samples_hint) +
            ", count=" + std::to_string(ctl.slot_count_hint) + ")");
      }
    }
  }

  auto it_taps = fields.find("taps");
  if (it_taps == fields.end() || it_taps->second.kind != JsonValue::Kind::Array) {
    return emit_rejection(ctx, "profile_swap: missing or non-array 'taps'");
  }
  const auto& taps_arr = it_taps->second.arr;
  if (taps_arr.empty()) {
    return emit_rejection(ctx, "profile_swap: taps array must not be empty");
  }
  if (taps_arr.size() > static_cast<std::size_t>(kDeviceMaxTaps)) {
    return emit_rejection(ctx, "profile_swap: taps array exceeds kDeviceMaxTaps (" +
                                std::to_string(kDeviceMaxTaps) + ")");
  }

  // Stage into a local ProfileShadow; only commit to ctl on full validation.
  ProfileShadow staged{};
  staged.n_taps = static_cast<int>(taps_arr.size());
  for (std::size_t k = 0; k < taps_arr.size(); ++k) {
    const auto& tap_val = taps_arr[k];
    if (tap_val.kind != JsonValue::Kind::Object) {
      return emit_rejection(ctx, "profile_swap: taps[" + std::to_string(k) + "] is not an object");
    }
    const auto& t = tap_val.obj;
    try {
      staged.taps[k].delay_samples = get_number(t, "delay_samples", 0.0);
      staged.taps[k].gain_db       = get_number(t, "gain_db", 0.0);
      staged.taps[k].phase_rad     = get_number(t, "phase_rad", 0.0);
      staged.taps[k].is_los        = get_bool  (t, "is_los", false);
      staged.taps[k].los_k_db      = get_number(t, "los_k_db", 0.0);
      staged.taps[k].los_angle_rad = get_number(t, "los_angle_rad", 0.0);
    } catch (const std::exception& e) {
      return emit_rejection(ctx, std::string("profile_swap: taps[") + std::to_string(k) + "]: " + e.what());
    }
    if (!std::isfinite(staged.taps[k].delay_samples) || staged.taps[k].delay_samples < 0.0 ||
        staged.taps[k].delay_samples > kMaxProfileDelaySamples) {
      return emit_rejection(ctx, "profile_swap: taps[" + std::to_string(k) +
                                  "].delay_samples out of range [0, 1023]");
    }
    if (staged.taps[k].gain_db < -100.0 || staged.taps[k].gain_db > 20.0) {
      return emit_rejection(ctx, "profile_swap: taps[" + std::to_string(k) +
                                  "].gain_db out of range [-100, 20]");
    }
  }

  // Optional fading sub-config.
  auto it_fading = fields.find("fading");
  if (it_fading != fields.end()) {
    if (it_fading->second.kind != JsonValue::Kind::Object) {
      return emit_rejection(ctx, "profile_swap: 'fading' must be an object when present");
    }
    const auto& f = it_fading->second.obj;
    try {
      staged.fading_enabled    = get_bool  (f, "enabled", false);
      staged.fading_f_d_max_hz = static_cast<float>(get_number(f, "f_d_max_hz", 0.0));
      staged.fading_grid_us    = static_cast<float>(get_number(f, "grid_us", 100.0));
      const std::string spec   = get_string(f, "spectrum", "jakes");
      if (spec != "jakes") {
        return emit_rejection(ctx, "profile_swap: only fading.spectrum='jakes' is supported in v2");
      }
      staged.fading_spectrum = 0;
    } catch (const std::exception& e) {
      return emit_rejection(ctx, std::string("profile_swap.fading: ") + e.what());
    }
  }

  std::uint64_t take_effect = 0;
  std::string slot_rejection;
  if (!read_take_effect_at_slot(ctx, fields, "profile_swap: ", take_effect, slot_rejection)) {
    return slot_rejection;
  }

  // A profile that cannot take effect is rejected here, while the caller can
  // still be told. `force` stores it all the same.
  try {
    staged.force = get_bool(fields, "force", false);
  } catch (const std::exception& e) {
    return emit_rejection(ctx, e.what());
  }
  if (!it_ctl->second->taps_updatable && !staged.force) {
    return emit_rejection(ctx,
        "profile_swap: link " + link_id + " is staged on the host, which reads the "
        "configured taps; a tap profile cannot take effect on it (send force to store it "
        "all the same)");
  }
  if (!profile_can_take_effect(*it_ctl->second, staged.force)) {
    return emit_rejection(ctx,
        "profile_swap: link " + link_id + " has no leading tdl step, so a tap profile "
        "cannot take effect on it (send force to store it all the same)");
  }
  if (!profile_fits_fading(*it_ctl->second, staged.n_taps)) {
    return emit_rejection(ctx,
        "profile_swap: link " + link_id + " fades and has a fading process for " +
        std::to_string(it_ctl->second->fading_taps_hint) + " taps; the profile has " +
        std::to_string(staged.n_taps));
  }

  // v2.3: optional batch_id. Same staging semantics as scalar updates.
  std::string maybe_reject;
  ControlServer::StagedBatch* target = resolve_optional_batch(ctx, fields, &maybe_reject);
  if (target == reinterpret_cast<ControlServer::StagedBatch*>(-1)) {
    return maybe_reject;
  }
  if (target != nullptr) {
    ControlServer::StagedOp op;
    op.kind    = ControlServer::StagedOp::Kind::ProfileSwap;
    op.link_id = link_id;
    op.profile = staged;
    target->ops.push_back(std::move(op));
    ctx.updates_applied.fetch_add(1, std::memory_order_relaxed);
    if (ctx.logger) {
      std::ostringstream o;
      o << "event=control_update link_id=" << link_id
        << " param=profile_swap"
        << " n_taps=" << staged.n_taps
        << " staged_in_batch";
      ctx.logger(o.str());
    }
    return std::string("{\"ok\":true,\"staged\":true}");
  }

  const LinkUpdateResult result = update_link(
      *it_ctl->second, take_effect, [&](LinkUpdate& update) { update.set_profile(staged); });
  count_applied(ctx, result);

  if (ctx.logger) {
    std::ostringstream o;
    o << "event=control_update link_id=" << link_id
      << " param=profile_swap"
      << " n_taps=" << staged.n_taps
      << " fading=" << (staged.fading_enabled ? "1" : "0")
      << " seqno=" << result.seqno
      << " take_effect_at_slot=" << take_effect;
    ctx.logger(o.str());
  }
  return make_update_reply(result, /*clears_delay_lines=*/true);
}

std::string handle_matrix_profile_swap(
    HandlerContext& ctx,
    const std::unordered_map<std::string, JsonValue>& fields)
{
  auto it_link = fields.find("link_id");
  if (it_link == fields.end() || it_link->second.kind != JsonValue::Kind::String) {
    return emit_rejection(ctx, "matrix_profile_swap: missing or non-string link_id");
  }
  const std::string& link_id = it_link->second.s;
  auto it_ctl = ctx.link_map.find(link_id);
  if (it_ctl == ctx.link_map.end() || it_ctl->second == nullptr) {
    return emit_rejection(ctx, "unknown link_id: " + link_id);
  }
  BrokerLinkControl& ctl = *it_ctl->second;
  if (!ctl.taps_updatable) {
    return emit_rejection(ctx,
        "matrix_profile_swap: dynamic matrices require the CUDA device-channel route; "
        "this link uses unsupported host staging");
  }
  if (ctl.fixed_mimo_declared) {
    return emit_rejection(ctx,
        "matrix_profile_swap: link " + link_id +
        " declares fixed_mimo; dynamic matrices require every Nr x Nt lane to be preallocated");
  }

  double nt_value = 0.0;
  double nr_value = 0.0;
  try {
    nt_value = get_number(fields, "nt", 0.0);
    nr_value = get_number(fields, "nr", 0.0);
  } catch (const std::exception& e) {
    return emit_rejection(ctx, e.what());
  }
  const int nt = static_cast<int>(nt_value);
  const int nr = static_cast<int>(nr_value);
  if (nt_value != static_cast<double>(nt) || nr_value != static_cast<double>(nr) ||
      nt <= 0 || nr <= 0) {
    return emit_rejection(ctx, "matrix_profile_swap: nt and nr must be positive integers");
  }
  if (nt != ctl.nt_hint || nr != ctl.nr_hint) {
    return emit_rejection(ctx,
        "matrix_profile_swap: dimensions " + std::to_string(nr) + "x" +
        std::to_string(nt) + " do not match prepared link " +
        std::to_string(ctl.nr_hint) + "x" + std::to_string(ctl.nt_hint));
  }
  const int lane_count = nt * nr;
  if (lane_count > kMaxCorrelatedLanes) {
    return emit_rejection(ctx, "matrix_profile_swap: Nr x Nt exceeds kMaxCorrelatedLanes (" +
                                std::to_string(kMaxCorrelatedLanes) + ")");
  }

  auto it_lanes = fields.find("lanes");
  if (it_lanes == fields.end() || it_lanes->second.kind != JsonValue::Kind::Array) {
    return emit_rejection(ctx, "matrix_profile_swap: missing or non-array 'lanes'");
  }
  if (it_lanes->second.arr.size() != static_cast<std::size_t>(lane_count)) {
    return emit_rejection(ctx, "matrix_profile_swap: lanes must contain exactly Nr x Nt entries");
  }

  bool force = false;
  try {
    force = get_bool(fields, "force", false);
  } catch (const std::exception& e) {
    return emit_rejection(ctx, e.what());
  }
  if (!profile_can_take_effect(ctl, force)) {
    return emit_rejection(ctx,
        "matrix_profile_swap: link " + link_id + " has no leading tdl step, so a tap "
        "profile cannot take effect on it (send force to store it all the same)");
  }
  std::uint64_t take_effect = 0;
  std::string slot_rejection;
  if (!read_take_effect_at_slot(ctx, fields, "matrix_profile_swap: ", take_effect,
                                slot_rejection)) {
    return slot_rejection;
  }

  MatrixProfileShadow staged{};
  staged.nt = nt;
  staged.nr = nr;
  staged.lane_count = lane_count;
  bool seen[kMaxCorrelatedLanes] = {};
  for (std::size_t entry_index = 0; entry_index < it_lanes->second.arr.size(); ++entry_index) {
    const auto& lane_value = it_lanes->second.arr[entry_index];
    if (lane_value.kind != JsonValue::Kind::Object) {
      return emit_rejection(ctx, "matrix_profile_swap: lanes[" +
                                  std::to_string(entry_index) + "] is not an object");
    }
    const auto& lane = lane_value.obj;
    double rx_value = 0.0;
    double tx_value = 0.0;
    try {
      rx_value = get_number(lane, "rx_port", -1.0);
      tx_value = get_number(lane, "tx_port", -1.0);
    } catch (const std::exception& e) {
      return emit_rejection(ctx, e.what());
    }
    const int rx = static_cast<int>(rx_value);
    const int tx = static_cast<int>(tx_value);
    if (rx_value != static_cast<double>(rx) || tx_value != static_cast<double>(tx) ||
        rx < 0 || rx >= nr || tx < 0 || tx >= nt) {
      return emit_rejection(ctx, "matrix_profile_swap: lane rx_port/tx_port is outside Nr x Nt");
    }
    const int lane_index = rx * nt + tx;
    if (seen[lane_index]) {
      return emit_rejection(ctx, "matrix_profile_swap: duplicate lane (rx_port=" +
                                  std::to_string(rx) + ", tx_port=" +
                                  std::to_string(tx) + ")");
    }
    seen[lane_index] = true;

    auto it_taps = lane.find("taps");
    if (it_taps == lane.end() || it_taps->second.kind != JsonValue::Kind::Array ||
        it_taps->second.arr.empty()) {
      return emit_rejection(ctx, "matrix_profile_swap: every lane requires a non-empty taps array");
    }
    if (it_taps->second.arr.size() > static_cast<std::size_t>(kDeviceMaxTaps)) {
      return emit_rejection(ctx, "matrix_profile_swap: lane taps exceed kDeviceMaxTaps (" +
                                  std::to_string(kDeviceMaxTaps) + ")");
    }
    auto& profile = staged.lanes[lane_index];
    profile.n_taps = static_cast<int>(it_taps->second.arr.size());
    profile.force = force;
    if (!profile_fits_fading(ctl, profile.n_taps)) {
      return emit_rejection(ctx,
          "matrix_profile_swap: link " + link_id + " fades and has a fading process for " +
          std::to_string(ctl.fading_taps_hint) + " taps; a lane profile has " +
          std::to_string(profile.n_taps));
    }
    for (std::size_t tap_index = 0; tap_index < it_taps->second.arr.size(); ++tap_index) {
      const auto& tap_value = it_taps->second.arr[tap_index];
      if (tap_value.kind != JsonValue::Kind::Object) {
        return emit_rejection(ctx, "matrix_profile_swap: lane tap is not an object");
      }
      try {
        auto& tap = profile.taps[tap_index];
        tap.delay_samples = get_number(tap_value.obj, "delay_samples", 0.0);
        tap.gain_db = get_number(tap_value.obj, "gain_db", 0.0);
        tap.phase_rad = get_number(tap_value.obj, "phase_rad", 0.0);
        tap.is_los = get_bool(tap_value.obj, "is_los", false);
        tap.los_k_db = get_number(tap_value.obj, "los_k_db", 0.0);
        tap.los_angle_rad = get_number(tap_value.obj, "los_angle_rad", 0.0);
        if (!std::isfinite(tap.delay_samples) || tap.delay_samples < 0.0 ||
            tap.delay_samples > kMaxProfileDelaySamples) {
          return emit_rejection(ctx, "matrix_profile_swap: tap delay_samples out of range [0, 1023]");
        }
        if (tap.gain_db < -100.0 || tap.gain_db > 20.0) {
          return emit_rejection(ctx, "matrix_profile_swap: tap gain_db out of range [-100, 20]");
        }
      } catch (const std::exception& e) {
        return emit_rejection(ctx, std::string("matrix_profile_swap: ") + e.what());
      }
    }
  }

  if (ctx.warmup_cap_slots > 0 && ctl.slot_count_hint > 0) {
    int required_samples = 0;
    for (int lane = 0; lane < staged.lane_count; ++lane) {
      for (int tap = 0; tap < staged.lanes[lane].n_taps; ++tap) {
        required_samples = std::max(
            required_samples,
            static_cast<int>(std::ceil(staged.lanes[lane].taps[tap].delay_samples)) +
                kTdlFracFilterTaps);
      }
    }
    const int warmup_span =
        (required_samples + ctl.slot_count_hint - 1) / ctl.slot_count_hint;
    if (warmup_span > ctx.warmup_cap_slots) {
      return emit_rejection(ctx,
          "matrix_profile_swap: warmup span " + std::to_string(warmup_span) +
          " slots exceeds --control-warmup-cap-slots " +
          std::to_string(ctx.warmup_cap_slots));
    }
  }

  std::string maybe_reject;
  ControlServer::StagedBatch* target = resolve_optional_batch(ctx, fields, &maybe_reject);
  if (target == reinterpret_cast<ControlServer::StagedBatch*>(-1)) {
    return maybe_reject;
  }
  if (target != nullptr) {
    ControlServer::StagedOp op;
    op.kind = ControlServer::StagedOp::Kind::MatrixProfileSwap;
    op.link_id = link_id;
    op.matrix_profile = staged;
    target->ops.push_back(std::move(op));
    ctx.updates_applied.fetch_add(1, std::memory_order_relaxed);
    return "{\"ok\":true,\"staged\":true}";
  }

  const LinkUpdateResult result = update_link(
      ctl, take_effect, [&](LinkUpdate& update) { update.set_matrix_profile(staged); });
  count_applied(ctx, result);
  if (ctx.logger) {
    std::ostringstream o;
    o << "event=control_update link_id=" << link_id
      << " param=matrix_profile_swap nt=" << nt << " nr=" << nr
      << " seqno=" << result.seqno;
    ctx.logger(o.str());
  }
  return make_update_reply(result, /*clears_delay_lines=*/true);
}

// ────────────────────────────────────────────────────────────────────────
// v2.3 batch handlers (control-thread-only state — open_batches map).
// ────────────────────────────────────────────────────────────────────────

std::string handle_batch_begin(
    HandlerContext& ctx,
    const std::unordered_map<std::string, JsonValue>& fields)
{
  auto it_id = fields.find("id");
  if (it_id == fields.end() || it_id->second.kind != JsonValue::Kind::String) {
    return emit_rejection(ctx, "batch_begin: missing or non-string 'id'");
  }
  const std::string& bid = it_id->second.s;
  if (bid.empty()) {
    return emit_rejection(ctx, "batch_begin: 'id' must be non-empty");
  }
  if (!ctx.open_batches) {
    return emit_rejection(ctx, "internal: batch staging unavailable");
  }
  if (ctx.open_batches->find(bid) != ctx.open_batches->end()) {
    return emit_rejection(ctx, "batch_begin: id already open: " + bid);
  }
  ctx.open_batches->emplace(bid, ControlServer::StagedBatch{});

  if (ctx.logger) {
    ctx.logger(std::string("event=control_batch_begin id=") + bid);
  }
  return std::string("{\"ok\":true,\"batch_id\":\"") + bid + "\"}";
}

std::string handle_batch_commit(
    HandlerContext& ctx,
    const std::unordered_map<std::string, JsonValue>& fields)
{
  auto it_id = fields.find("id");
  if (it_id == fields.end() || it_id->second.kind != JsonValue::Kind::String) {
    return emit_rejection(ctx, "batch_commit: missing or non-string 'id'");
  }
  const std::string& bid = it_id->second.s;
  if (!ctx.open_batches) {
    return emit_rejection(ctx, "internal: batch staging unavailable");
  }
  auto it_batch = ctx.open_batches->find(bid);
  if (it_batch == ctx.open_batches->end()) {
    return emit_rejection(ctx, "batch_commit: unknown id: " + bid);
  }

  // The commit's take_effect_at_slot is the one that counts: a value sent with
  // a staged request is not kept.
  std::uint64_t apply_at = 0;
  std::string slot_rejection;
  if (!read_take_effect_at_slot(ctx, fields, "batch_commit: ", apply_at, slot_rejection)) {
    return slot_rejection;
  }

  // The staged operations of one link are applied by one update_link() call,
  // in the order they were staged. They take effect in one window: the node
  // thread takes all of them or none.
  struct LinkOps {
    const std::string* link_id = nullptr;
    BrokerLinkControl* ctl = nullptr;
    std::vector<const ControlServer::StagedOp*> ops;
    bool clears_delay_lines = false;
    LinkUpdateResult result;
  };
  std::vector<LinkOps> links;
  for (const auto& op : it_batch->second.ops) {
    auto link = std::find_if(links.begin(), links.end(),
                             [&](const LinkOps& l) { return *l.link_id == op.link_id; });
    if (link == links.end()) {
      links.push_back(LinkOps{.link_id = &op.link_id, .ctl = ctx.link_map.at(op.link_id)});
      link = std::prev(links.end());
    }
    link->ops.push_back(&op);
    link->clears_delay_lines |= op.kind == ControlServer::StagedOp::Kind::ProfileSwap ||
                                op.kind == ControlServer::StagedOp::Kind::MatrixProfileSwap;
  }
  for (auto& link : links) {
    link.result = update_link(*link.ctl, apply_at, [&](LinkUpdate& update) {
      for (const ControlServer::StagedOp* op : link.ops) {
        switch (op->kind) {
          case ControlServer::StagedOp::Kind::Scalar:
            update.values.*(find_param_spec(op->param)->field) = static_cast<float>(op->value);
            break;
          case ControlServer::StagedOp::Kind::ProfileSwap:
            update.set_profile(op->profile);
            break;
          case ControlServer::StagedOp::Kind::MatrixProfileSwap:
            update.set_matrix_profile(op->matrix_profile);
            break;
          case ControlServer::StagedOp::Kind::CorrelationSwap:
            update.set_correlation(op->correlation);
            break;
        }
      }
    });
    if (link.result.retimed_pending) {
      ctx.updates_retimed.fetch_add(1, std::memory_order_relaxed);
    }
  }

  ctx.batches_committed.fetch_add(1, std::memory_order_relaxed);
  if (ctx.logger) {
    std::ostringstream o;
    o << "event=control_batch_commit id=" << bid
      << " link_count=" << links.size()
      << " apply_at_slot=" << apply_at;
    ctx.logger(o.str());
  }

  std::ostringstream rep;
  rep << "{\"ok\":true,\"batch_id\":\"" << json_escape(bid)
      << "\",\"backend\":\""
      << json_escape(ctx.backend_name.empty() ? "unknown" : ctx.backend_name)
      << "\",\"link_count\":" << links.size()
      << ",\"apply_at_slot\":" << apply_at << ",\"links\":[";
  bool first = true;
  for (const auto& link : links) {
    if (!first) rep << ',';
    first = false;
    rep << "{\"link_id\":\"" << json_escape(*link.link_id) << "\","
        << update_reply_fields(link.result, link.clears_delay_lines) << '}';
  }
  rep << "]}";
  ctx.open_batches->erase(it_batch);
  return rep.str();
}

std::string handle_batch_abort(
    HandlerContext& ctx,
    const std::unordered_map<std::string, JsonValue>& fields)
{
  auto it_id = fields.find("id");
  if (it_id == fields.end() || it_id->second.kind != JsonValue::Kind::String) {
    return emit_rejection(ctx, "batch_abort: missing or non-string 'id'");
  }
  const std::string& bid = it_id->second.s;
  if (!ctx.open_batches) {
    return emit_rejection(ctx, "internal: batch staging unavailable");
  }
  auto it_batch = ctx.open_batches->find(bid);
  if (it_batch == ctx.open_batches->end()) {
    return emit_rejection(ctx, "batch_abort: unknown id: " + bid);
  }
  const std::size_t dropped = it_batch->second.ops.size();
  ctx.open_batches->erase(it_batch);
  ctx.batches_aborted.fetch_add(1, std::memory_order_relaxed);
  if (ctx.logger) {
    std::ostringstream o;
    o << "event=control_batch_aborted id=" << bid << " dropped_ops=" << dropped;
    ctx.logger(o.str());
  }
  return std::string("{\"ok\":true,\"dropped_ops\":") + std::to_string(dropped) + "}";
}

}  // namespace

std::string ControlServer::handle_message(const std::string& request_body)
{
  msgs_received_.fetch_add(1, std::memory_order_relaxed);

  HandlerContext ctx{link_map_, updates_applied_, updates_rejected_, updates_retimed_,
                     batches_committed_, batches_aborted_,
                     config_.logger, &open_batches_,
                     config_.warmup_cap_slots, config_.backend_name};

  std::unordered_map<std::string, JsonValue> fields;
  try {
    JsonReader r(request_body);
    fields = r.read_flat_object();
  } catch (const std::exception& e) {
    return emit_rejection(ctx, std::string("malformed JSON: ") + e.what());
  }

  // v2 dispatch on message type. Default "scalar" preserves v1 wire
  // compatibility: v1 clients omit the field and hit the scalar path
  // unchanged.
  std::string type_str;
  try {
    type_str = get_string(fields, "type", "scalar");
  } catch (const std::exception& e) {
    return emit_rejection(ctx, e.what());
  }

  if (type_str == "scalar")       return handle_scalar_update(ctx, fields);
  if (type_str == "profile_swap") return handle_profile_swap (ctx, fields);
  if (type_str == "matrix_profile_swap") return handle_matrix_profile_swap(ctx, fields);
  if (type_str == "correlation_swap") return handle_correlation_swap(ctx, fields);
  if (type_str == "batch_begin")  return handle_batch_begin  (ctx, fields);
  if (type_str == "batch_commit") return handle_batch_commit (ctx, fields);
  if (type_str == "batch_abort")  return handle_batch_abort  (ctx, fields);
  return emit_rejection(ctx, std::string("unknown message type: ") + type_str);
}


void ControlServer::run_loop()
{
  void* ctx = zmq_ctx_new();
  if (ctx == nullptr) return;
  void* sock = zmq_socket(ctx, ZMQ_REP);
  if (sock == nullptr) { zmq_ctx_term(ctx); return; }
  const int timeout = config_.recv_timeout_ms;
  zmq_setsockopt(sock, ZMQ_RCVTIMEO, &timeout, sizeof(timeout));
  if (zmq_bind(sock, config_.endpoint.c_str()) != 0) {
    zmq_close(sock);
    zmq_ctx_term(ctx);
    return;
  }

  while (!stop_requested_.load(std::memory_order_relaxed)) {
    zmq_msg_t req_msg;
    zmq_msg_init(&req_msg);
    const int rc = zmq_msg_recv(&req_msg, sock, 0);
    if (rc < 0) {
      zmq_msg_close(&req_msg);
      // EAGAIN from the timeout is the normal loop-around path.
      if (zmq_errno() == EAGAIN) continue;
      break;
    }
    const std::string body(static_cast<const char*>(zmq_msg_data(&req_msg)),
                           static_cast<std::size_t>(zmq_msg_size(&req_msg)));
    zmq_msg_close(&req_msg);

    const std::string reply = handle_message(body);
    zmq_send(sock, reply.data(), reply.size(), 0);
  }

  zmq_close(sock);
  zmq_ctx_term(ctx);
}

// v3.0 TM2: telemetry-publisher loop. Owns its own ZMQ context so a
// hung subscriber can't backpressure the REP control plane. Per tick,
// iterates the link_map and sends one PUB frame per link, with link_id
// as the topic prefix (TM3 below). Sleeps `1 / telemetry_rate_hz`
// between ticks; tunable via ControlServerConfig.
void ControlServer::run_telemetry_loop()
{
  void* ctx = zmq_ctx_new();
  if (ctx == nullptr) return;
  void* sock = zmq_socket(ctx, ZMQ_PUB);
  if (sock == nullptr) { zmq_ctx_term(ctx); return; }

  // Default send HWM is 1000 messages. At the 500 Hz × 2 links the web
  // UI runs on that is ~1 second of buffered frames before drops; at
  // 500 Hz × 16 links it is ~125 ms. Frames are sent ZMQ_DONTWAIT, so a
  // stalled subscriber costs dropped samples (counted in
  // telemetry_drops_) rather than backpressure on this loop. Operator
  // can dial the rate down for thicker buffers.
  if (zmq_bind(sock, config_.telemetry_endpoint.c_str()) != 0) {
    zmq_close(sock);
    zmq_ctx_term(ctx);
    return;
  }

  const double rate = config_.telemetry_rate_hz > 0.0
                      ? config_.telemetry_rate_hz : 20.0;
  const auto period = std::chrono::microseconds(
      static_cast<long long>(1'000'000.0 / rate));

  while (!stop_requested_.load(std::memory_order_relaxed)) {
    const auto wake = std::chrono::steady_clock::now() + period;

    for (const auto& [link_id, ctl_ptr] : link_map_) {
      if (ctl_ptr == nullptr) continue;
      const TelemetrySnapshot ts = read_telemetry_snapshot(*ctl_ptr);
      const double deadline_usage_percent = ts.slot_deadline_us > 0.0
          ? (ts.channel_process_us / ts.slot_deadline_us) * 100.0
          : 0.0;
      const double deadline_miss_percent = ts.slot_process_count > 0
          ? (static_cast<double>(ts.slot_deadline_miss_count) /
             static_cast<double>(ts.slot_process_count)) * 100.0
          : 0.0;
      const double nominal_deadline_us = ts.sample_rate_hz > 0
          ? (static_cast<double>(ts.nominal_slot_samples) * 1'000'000.0 /
             static_cast<double>(ts.sample_rate_hz))
          : 0.0;
      const double nominal_usage_percent = nominal_deadline_us > 0.0
          ? (ts.nominal_latest_estimated_us / nominal_deadline_us) * 100.0
          : 0.0;
      const double nominal_miss_percent = ts.nominal_slot_count > 0
          ? (static_cast<double>(ts.nominal_deadline_miss_count) /
             static_cast<double>(ts.nominal_slot_count)) * 100.0
          : 0.0;
      const double fragment_call_percent = ts.slot_process_count > 0
          ? (static_cast<double>(ts.fragment_call_count) /
             static_cast<double>(ts.slot_process_count)) * 100.0
          : 0.0;
      const double fragmented_slot_percent = ts.nominal_slot_count > 0
          ? (static_cast<double>(ts.fragmented_nominal_slot_count) /
             static_cast<double>(ts.nominal_slot_count)) * 100.0
          : 0.0;

      // Build the JSON frame. link_id as topic prefix → subscribers
      // filter via setsockopt(ZMQ_SUBSCRIBE, "ue0-gnb0", …). Frame
      // body is the prefix followed by a space and the JSON payload.
      std::ostringstream f;
      f << link_id << " "
        << "{\"event\":\"telemetry\","
        << "\"link_id\":\"" << link_id << "\","
        << "\"backend\":\""
        << json_escape(config_.backend_name.empty() ? "unknown" : config_.backend_name)
        << "\","
        << "\"process_id\":" << static_cast<long long>(::getpid()) << ","
        << "\"slot\":" << ts.slot << ","
        << "\"seqno\":" << ts.live_seqno << ","
        << "\"live\":{"
        <<   "\"path_loss_db\":"        << ts.live.path_loss_db        << ","
        <<   "\"awgn_snr_db\":"         << ts.live.awgn_snr_db         << ","
        <<   "\"cfo_hz\":"              << ts.live.cfo_hz              << ","
        <<   "\"tap0_delay_samples\":"  << ts.live.tap0_delay_samples  << ","
        <<   "\"tap0_gain_db\":"        << ts.live.tap0_gain_db        << ","
        <<   "\"tap0_phase_rad\":"      << ts.live.tap0_phase_rad      << ","
        <<   "\"los_k_db\":"            << ts.live.los_k_db
        << "},"
        << "\"profile_active\":"   << (ts.profile_active ? "true" : "false") << ","
        << "\"matrix_profile_active\":"
        <<   (ts.matrix_profile_active ? "true" : "false") << ","
        << "\"array\":{\"nt\":" << ts.nt << ",\"nr\":" << ts.nr << "},"
        << "\"pruning\":{\"active\":" << (ts.active ? "true" : "false") << ",\"gain_db\":";
      // A link with no gain at all has a gain of minus infinity in dB, which
      // JSON cannot carry.
      if (std::isfinite(ts.gain_db)) {
        f << ts.gain_db;
      } else {
        f << "null";
      }
      f << "},"
        << "\"warmup_until_slot\":" << ts.warmup_until_slot << ","
        << "\"warmup_event_seq\":" << ts.warmup_event_seq << ","
        << "\"warmup_profile_seqno\":" << ts.warmup_profile_seqno << ","
        << "\"warmup_begin_slot\":" << ts.warmup_begin_slot << ","
        << "\"warmup_end_slot\":" << ts.warmup_end_slot << ","
        << "\"warmup_begin_unix_ns\":" << ts.warmup_begin_unix_ns << ","
        << "\"warmup_end_unix_ns\":" << ts.warmup_end_unix_ns << ","
        << "\"slot_processing\":{"
        <<   "\"scope\":\"destination_superposition\","
        <<   "\"processed_samples\":" << ts.processed_samples << ","
        <<   "\"sample_rate_hz\":" << ts.sample_rate_hz << ","
        <<   "\"deadline_us\":" << ts.slot_deadline_us << ","
        <<   "\"elapsed_us\":" << ts.channel_process_us << ","
        <<   "\"usage_percent\":" << deadline_usage_percent << ","
        <<   "\"deadline_met\":"
        <<     ((ts.slot_deadline_us > 0.0 && ts.channel_process_us <= ts.slot_deadline_us)
                  ? "true" : "false")
        <<   ",\"cumulative\":{"
        <<     "\"unit\":\"processing_call\","
        <<     "\"processed_slots\":" << ts.slot_process_count << ","
        <<     "\"deadline_misses\":" << ts.slot_deadline_miss_count << ","
        <<     "\"deadline_miss_percent\":" << deadline_miss_percent << ","
        <<     "\"max_elapsed_us\":" << ts.slot_process_max_us << ","
        <<     "\"p95_elapsed_us\":" << ts.slot_process_p95_us << ","
        <<     "\"p99_elapsed_us\":" << ts.slot_process_p99_us << ","
        <<     "\"percentile_resolution_us\":1"
        <<   "}"
        <<   ",\"calls\":{"
        <<     "\"processed_calls\":" << ts.slot_process_count << ","
        <<     "\"deadline_misses\":" << ts.slot_deadline_miss_count << ","
        <<     "\"deadline_miss_percent\":" << deadline_miss_percent
        <<   "}"
        <<   ",\"nominal\":{"
        <<     "\"slot_samples\":" << ts.nominal_slot_samples << ","
        <<     "\"pending_samples\":" << ts.nominal_pending_samples << ","
        <<     "\"pending_estimated_us\":" << ts.nominal_pending_estimated_us << ","
        <<     "\"completed_slots\":" << ts.nominal_slot_count << ","
        <<     "\"latest_estimated_us\":" << ts.nominal_latest_estimated_us << ","
        <<     "\"deadline_us\":" << nominal_deadline_us << ","
        <<     "\"usage_percent\":" << nominal_usage_percent << ","
        <<     "\"deadline_met\":"
        <<       ((ts.nominal_slot_count > 0 &&
                   ts.nominal_latest_estimated_us <= nominal_deadline_us)
                    ? "true" : "false") << ","
        <<     "\"deadline_misses\":" << ts.nominal_deadline_miss_count << ","
        <<     "\"deadline_miss_percent\":" << nominal_miss_percent << ","
        <<     "\"max_estimated_us\":" << ts.nominal_process_max_us << ","
        <<     "\"p95_estimated_us\":" << ts.nominal_process_p95_us << ","
        <<     "\"p99_estimated_us\":" << ts.nominal_process_p99_us << ","
        <<     "\"estimation\":\"sample_proportional_call_time\","
        <<     "\"percentile_resolution_us\":1"
        <<   "}"
        <<   ",\"fragments\":{"
        <<     "\"calls\":" << ts.fragment_call_count << ","
        <<     "\"call_percent\":" << fragment_call_percent << ","
        <<     "\"samples\":" << ts.fragment_sample_count << ","
        <<     "\"min_samples\":" << ts.fragment_min_samples << ","
        <<     "\"max_samples\":" << ts.fragment_max_samples << ","
        <<     "\"fragmented_nominal_slots\":" << ts.fragmented_nominal_slot_count << ","
        <<     "\"fragmented_nominal_slot_percent\":" << fragmented_slot_percent
        <<   "}"
        << "}"
        << "}";
      const std::string frame = f.str();

      const int rc = zmq_send(sock, frame.data(), frame.size(), ZMQ_DONTWAIT);
      if (rc >= 0) {
        telemetry_frames_.fetch_add(1, std::memory_order_relaxed);
      } else if (zmq_errno() == EAGAIN) {
        telemetry_drops_.fetch_add(1, std::memory_order_relaxed);
      }
    }

    // Sleep until the next tick. Subdivide so stop() latency stays
    // bounded by ~10 ms instead of by the telemetry period (which at
    // 1 Hz would otherwise mean a 1-second stop delay), but clamp each
    // slice to the time actually left before `wake`. A fixed 10 ms slice
    // overshoots every period shorter than that, which silently capped
    // the publisher near 100 Hz no matter how high telemetry_rate_hz was
    // set (500 Hz asks for a 2 ms period).
    constexpr auto kMaxSleepSlice = std::chrono::microseconds(10'000);
    for (;;) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= wake) break;
      if (stop_requested_.load(std::memory_order_relaxed)) break;
      const auto remaining =
          std::chrono::duration_cast<std::chrono::microseconds>(wake - now);
      std::this_thread::sleep_for(std::min(remaining, kMaxSleepSlice));
    }
  }

  zmq_close(sock);
  zmq_ctx_term(ctx);
}

}  // namespace ocg
