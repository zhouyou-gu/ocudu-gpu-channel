# Workspace Harness

Reusable workflow and preferences. File ownership and update rules are defined in `AGENT.md`; mission and current state belong in their respective files.

## Operating Loop

1. Read `AGENT.md`, `AGENT_GOAL.md`, `AGENT_HARNESS.md`, then `AGENT_PROGRESS.md`.
2. Confirm scope, identify the active task, and inspect relevant source and existing edits.
3. Make the scoped change, check consistency, and apply `AGENT.md`'s update dispatcher.
4. Finish at a stable handoff with accurate state, evidence, blockers and resume point.

## Repository and Runtime

- Organize by responsibility: runnable components in `apps/`, scenarios in `use_cases/`, external patches and revision pins in `integrations/`, and orchestration in `scripts/`. Keep shared workspace locks with their workflows.

- Deliver UE/gNB fixes as separate local patches with reproducible application and validation; preserve upstream source checkouts.

- Local source is canonical; the RTX 5090 workstation is a reproducible validation mirror. Keep remote builds, dependencies, logs, captures and datasets outside tracked source unless deliberately promoted.
- For demo handoffs to a fresh machine, assume only its factory OS and vendor driver. Specify installation before first use of each added tool; keep existing-container details separate and distinguish tested runtime steps from untested fresh-host provisioning.
- Run all validation on the RTX 5090, including CPU reference tests. Do not run backend tests on the user's PC. Run platform-specific benchmarks on the target explicitly requested by the user, matching source revision, workloads and timing definitions across platforms.
- At the end of every stage of emulator work, also run the unit tests, the fingerprint comparison and the relay stages on the DGX Spark, in a throwaway container and an isolated folder. Do not wait to be asked (user decision, 2026-12-08).
- Keep workstation credentials in ignored `.config`, with placeholders only in `.config.example`. Load settings through `scripts/remote/common.sh`; run helpers with Bash, never source them from zsh or source `.config` directly.
- Bootstrap remote dependencies in user space; do not use sudo/apt without an explicit change to that constraint.
- Build UEs from `https://github.com/zhouyou-gu/srsRAN_4G.git`, pinning each baseline/fixed image to an exact commit. Do not silently substitute upstream or release images.
- Retain contributor history through normal merges, verify ancestry, and commit integration fixes separately; do not squash or rebase contributions.
- When asked to consolidate into main, merge in the current folder, preserve pending edits, and report conflicts. Resolve conflicts when authorized; local merge authorization does not imply publication.
- Preserve the requested demonstration scenario and movement. Label stationary runs as diagnostic controls.
- For live Web inspection, leave the actual OCUDU runtime available for a stated window and provide one dashboard for all configured gNBs.

## Architecture and Timing

- Use one gain threshold for pruning and reactivation. Decide independently for each TX/RX port pair and test equality from both sides. Preserve the shared channel update boundary and clock. Check mixed active and pruned edges at one receiving port. Compare the entire first window after reactivation with a continuously active edge, including delay history across ring wraparound. Only a structural profile change starts a new history.

- Use the full terms “discrete GPU architecture” and “unified memory architecture” consistently in slide text, chart labels and notes. Keep CPU and GPU model names alongside platform comparisons.

- Verify external OCUDU/ZMQ behavior against source, documentation or runtime evidence, and record the source for durable claims. Distinguish facts from project intent and inference.
- Keep CUDA as the primary target; label CPU use as reference, baseline, development or unported-model fallback.
- Prefer configurable topologies and per-edge models. Assume a single link only when the task requires it.
- Follow the srsRAN GRC broker: independent per-direction REQ pullers and REP servers with symmetric throttling. Hold requests until processed IQ exists; never zero-fill replies.
- For GPU launches, the manager sets only the window limit. The GPU selects the common length from all configured TX clocks, including pruned inputs. For indexed launches, the broker reserves the upper bound and publishes only the completed prefix. The GPU reads the latest applicable channel state, selects the length and processes the window without a CPU round trip between selection and processing. Test empty inputs, delayed updates, limit changes and noise folding.
- Bind TX rings once for GPU filtering. Retain the maximum supported delay plus interpolation before the slowest reader regardless of pruning. Use the port ring for past and current samples and preserve each edge’s first valid sample index. Index each source on the GPU from the receiving node’s window start and the ring’s logical capacity. For port noise folding, use the configured mean power of each transmitting port and the current pruned edge gains in the manager. Keep folding independent of IQ and window length. Test silence and gain changes. Keep active edge SNR measurements separate. Preserve CPU sample access for host staging and reference processing.
- End a window where the samples end. A fixed window dead-locks lock-step radios whose lead is shorter than the window.
- Keep one time per radio node: read every incoming edge at the node clock, and stop the run on a sequence gap instead of moving one edge.
- Bound immediate catch-up credit to one publication unit; limit sustained recovery separately from the retained clock delay, and account at actual publication after late wakes.
- Treat a peer's IQ request as demand, not proof of available buffer space; inspect its receive loop before using requests to control pacing.
- Before blaming peer back pressure, inspect executor sharing: a retry can deadlock when its thread also services the drain.
- When replacing polling with notifications, count late wakeups even when data is ready; preserve a predicate or generation ticket that prevents lost notifications.
- When moving ownership, preserve values that differed per old owner. Share the decision without accidentally sharing distinct lane coefficients.
- Check where foreign-stack parameters bind: CLI, initialization, signaling or relative files. Do not assume later signaling repairs initialization defaults.
- Check antenna dimensions and published endpoints against each launcher's selected topology in every supported mode; validate corrected live paths with real peers.
- In rootless namespaces, capability probes may promise privileges the kernel refuses. Drop misleading capabilities, such as `CAP_SYS_NICE` via `setpriv --bounding-set -sys_nice`, so foreign binaries use their fallback; do not patch or grant privilege blindly.

## Issue Tracking

- Track confirmed defects, regressions, measured limitations and failed qualification in GitHub Issues for the project's origin repository. Search existing open and closed issues before creating one; update the existing issue when its scope matches.
- Keep one concise record per issue in `docs/issues/NNNN-short-name.md`, linked from `docs/issues/README.md`. Include the GitHub URL, dated status, affected component/platform, observed and expected behavior, reproduction, findings versus unknowns, evidence and closure checks.
- GitHub owns live status, assignments and discussion; local records preserve technical context. Update both when findings, fixes or validation change; link the fix and verification before closing, and distinguish unpublished changes from delivered fixes.
- Record issues as part of the work rather than leaving them only in progress notes or logs. Keep planned features in design documents unless an issue is explicitly requested or a measured limitation needs tracking.
- Keep issue bodies and local records free of bulk logs, raw traces, private host details and credentials. Link concise reports and evidence identifiers; retain raw artifacts in ignored validation storage. If GitHub is unavailable, record the pending issue locally and report the blocker without inventing an issue number.

## Validation and Evidence

- Keep broker I/O separate from window selection and kernel launch. For GPU replay, verify that advancing the sample clock alone leaves the graph unchanged, and test the first window after each configuration change.
- To isolate CUDA launch overhead, keep receiver grouping, window selection, kernel order, grid sizes, receiver processing and completion waits fixed. Check host launches and device execution separately.
- Verify inter-window overlap from GPU kernel timestamps and dependency order. Report the number of shared launches separately from the number of receiver submissions, and distinguish GPU execution time from broker processing time.
- Pair data-path changes with timing, throughput, buffering and IQ-continuity checks. Strict real-time gates fail on any starvation, queue overflow, sequence gap or ZMQ error.
- Verify every radio's speed using cumulative IQ samples or slot progress against wall time. Claim UE capacity only when the gNB and every UE meet timing; attachment and comparison-audit passes are separate. Distinguish pacing, achieved rate and OS priority; record shared resources before attributing delays.
- Observe shared-host activity outside the test container; its process namespace cannot reveal work in other containers.
- Keep diagnostic tests short and traces bounded. Archive detailed evidence outside Git; publish concise results, exclude logs/raw captures from new commits, and record cleanup.
- Trace timer expiry, CPU dispatch and the transport/queue threads feeding a consumer before changing priority. Use the observer's cgroup namespace and verify effective CPU placement; restore temporary IRQ and workqueue settings.
- Distinguish CPU-bound kernel work from unbound workqueues: IRQ affinity and the unbound workqueue mask do not exclude bound callbacks from a radio CPU. Keep continuously polling radio workers out of FIFO scheduling when evaluating transport priority.
- Inspect every pacing layer in a software-radio path. A per-block relative sleep adds processing and wake-up overhead to radio time; when the broker supplies the clock, test removal of redundant peer pacing without disabling the broker's rate limit.
- Prove live connectivity with real gNB, UE and core processes, antenna mappings, registration, PDU sessions and traffic. Synthetic peers prove broker behavior only. Check both UEs, actual serving PCIs and both scheduler feeds in multi-gNB cases.
- Exercise capabilities through the shipping top-level path and add regression coverage or mark them unproven. Inspect actual stack construction and event dispatch; component or alternate-stack tests alone are insufficient.
- Assert nonzero work and expected parsed-record counts before evaluating thresholds. Recheck log parsers after producer renames.
- Recompute output independently from declared configuration and boundary IQ captures. Traffic counters alone do not prove channel computation; identify any evidence that relies on internal accounting.
- Demonstrate the failure mechanism before fixing it. Use causal or mutation probes; a passing run alone does not prove why the fix works.
- For rejection tests, satisfy other rules and confirm removing the targeted rule makes the test fail.
- For behavior-preserving refactors, compare bit-exact output fingerprints against the prior revision as well as running tests.
- Change a link's pending channel state only through `update_link()`, and read it only under that link's mutex. Run `scripts/remote/cpu-ctest.sh --tsan` after any change to state that two threads touch.
- A node waits for every incoming edge, pruned or not (user decision, 2026-12-08). Without the wait, two cells joined only by pruned edges drift apart until the rings between them are full; the live two-cell gate showed it.
- Build one revision per remote build directory. After building another revision in a shared directory, clean it before building the working tree again.
- Pass one test name to `-R` of `scripts/remote/cpu-ctest.sh` because the remote shell splits a pattern at `|`. Schedule broker test suites separately on each host because they bind the same loopback ports.
- After a mutation probe, give the restored source file a new modification time before the next remote run. The upload keeps file times, so a build can keep the object compiled from the probe.
- Judge stochastic quantities against an ensemble or the exact realization's analytic prediction; state which the test uses. Check analytic expectations before changing tolerances and record measured spread beside them.
- Compare defect statistics in passing and failing runs before assuming distinct failure states. Check whether protocol silence, such as DTX, is legitimate before treating absence as a fault.
- Extract probe helpers from shipping source; label any stand-in explicitly.
- For interposed diagnostics, verify dependencies and startup on every target executable; a library loaded later by a radio plugin is unavailable to an earlier constructor. Confine observers to the processes being measured.
- Keep optional behavior behind opt-in switches and prove default artifacts unchanged by diff. Start diagnostic traffic after the gate verdict and log it separately.
- Match injected traffic cadence to the instrument's reporting window; support subsecond intervals when needed.
- Label every performance result with CPU and GPU models, sample rate, topology, model chain, backend and run duration. Publish measured envelopes; keep unmeasured scale claims in planned work.
- In paced bench runs, compare each row's call count with nodes × rate before comparing times; a row short of its count is overloaded. Keep added measurement threads off the lock that accounts the calls.

## Metrics and UI

- Keep current-state polling separate from retained chart history. Measure response size and end-to-end latency at the producer's actual rate; reduce or compress payloads before increasing timeouts, and preserve visible failure handling.

- On shared metric buses, update only the reporting producer's fields and maintain per-group timestamps. An absent field does not mean zero.
- Before accepting zero runtime-fault counters, verify that the active backend emits them; corroborate uninstrumented waits with boundary timing.
- Read producer serialization before formatting values. Map sentinels to “not reported,” identify clamp bounds, and explain ambiguous defaults.
- Keep transport liveness, metric freshness and UE connectivity separate; cached or advancing telemetry alone does not prove working traffic.

## Documentation and Handoff

- Keep recurring components in the same positions and sizes across related slides; add detail within those regions instead of moving the components between slides.

- Match reference slides’ connector style, using one line weight and arrowhead size across a deck. Apply colors consistently by role, keep paths clear of labels, and keep native connectors above diagram backgrounds.

- Maintain current English guidance in the Markdown site; link canonical glossary, status and interface pages. Preserve dated evidence and legacy routes, and validate the built artifact before publication.
- Keep personal paths, private host details and agent-interaction narration out of public guidance and code comments. Use technical facts and portable paths; preserve contributor attribution, fixture contracts and historical evidence.

- Preserve wording that works and make the smallest scoped edit. Inspect user edits first and treat them as intentional unless context contradicts them.
- Write concise, natural technical English for informed newcomers. Define concepts before using them; structure arguments as problem, limitation, method, contribution and evidence.
- Support implementation claims with source/version/date or runtime evidence. Separate facts, design choices, inference and open questions; parser acceptance is not runtime proof.
- Match terminology to actual granularity and use one name per concept. Say “edge” in prose; retain `link_id`, `link_key` and `links:` as API names, documenting the distinction once.
- Keep spelling, terminology, measured values and rounding consistent across README, reference and supporting artifacts. Use short parallel headings and explicit figure/section references with concise captions.
- Settle the primary artifact's logic before updating derived material. Keep bodies concise and move necessary detail into the technical reference.
- Update planned sections when decisions are deferred. When code lands, update every current-state section it makes false, including definitions, diagrams and invariants.
- After restructuring, check all internal anchors and cross-document section references.
- Use the README contributor table for public names, affiliations, profiles and roles. Use given-name/family-name order, Name (Affiliation) bylines and an expanded affiliation column. Propagate confirmed corrections to current docs; preserve Git authorship and historical evidence.
- Keep rules short and general; record outcomes, evidence and unresolved limits concisely. Avoid repeating historical examples or superseded intermediate states; follow `AGENT.md` for ledger retention and updates.
- Leave touched artifacts consistent, progress current and reusable lessons in this harness before handoff.

## Reusable Preferences

- Use `AGENT_VOCABULARY.md` as the wording authority for all documents and code; add missing words there before first use and apply its merge rule.

## Progress Entries

- Limit each new or revised entry to one bullet, at most two sentences and 40 words. Use one entry per meaningful change; do not split verbose narration across bullets to evade the limit.
- State the outcome, decisive validation and any remaining blocker. Include a commit or evidence link only when useful for resuming work.
- Link detailed logs, commands, hashes, measurements and investigation history instead of copying them into progress.
- Record only changed state; omit repeated context, routine steps and unchanged results. Update the resume point only when it changes, preserving ledger history under `AGENT.md`.
- Before finishing, check every added or revised entry against these limits and shorten any that exceed them.
