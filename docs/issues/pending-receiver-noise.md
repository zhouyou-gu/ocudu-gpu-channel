# Receiver noise omitted in direct processor calls

**18 December 2026.** Fixed and verified locally. Publication to the [issue tracker](https://github.com/zhouyou-gu/ocudu-gpu-channel/issues) is pending.

## Reproduction and impact

At `069b3c2`, configure a two-port receiver with an AWGN floor and folding enabled. Prune one edge at each port, then supply a null receiver model to the processor. The manager reports the omitted powers even though neither output receives them. The matrix profile test checked the reported values alone. The indexed CUDA launcher also accepted the call.

Without folding, a direct CUDA call could replace the configured floor with an SNR-only receiver. The receiver parameters were built before the summed signal was available, leaving no reference for the requested SNR. The broker normally passes the configured model. These reproductions concern callers that supply a separate model.

## Resolution and checks

CPU and CUDA processing now require an explicit receiver AWGN power when folding is enabled. Every CUDA receiver AWGN step requires a finite, nonnegative power. Direct setup rejects folding without a threshold. Configuration checks reject nonfinite AWGN parameters.

Run `config`, `interference_pruning`, `matrix_profile_history` and `cuda_device_launcher` with CTest. The matrix case compares both output rows against the same noise realizations with powers of 0.09 and 0.004 added to the configured floor. The launcher case rejects invalid calls before submission and checks fixed noise across changing window lengths.

On 18 December, all 21 CUDA and 17 CPU tests passed on each of the RTX 5090 and DGX Spark. The local validation record is `noise-window-20261218`. Closure requires linking the published correction and the verification results.
