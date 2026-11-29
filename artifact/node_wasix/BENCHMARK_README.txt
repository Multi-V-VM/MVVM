Node/WASIX + GLM-5.3 / SWE-bench benchmark
=======================================

Model backend
The user-selected backend is Zhipu GLM-5.3 through the Anthropic-compatible
Messages endpoint, https://api.z.ai/api/anthropic/v1/messages. This is not an
Anthropic Claude model and the custom harness is not Claude Code.
https://docs.z.ai/guides/llm/glm-5.3

run_swebench.py accepts --provider zhipu --model glm-5.3 and reads credentials
from ZHIPUAI_API_KEY, ZAI_API_KEY, ANTHROPIC_AUTH_TOKEN/ANTHROPIC_API_KEY, or the
env object in ~/.claude/settings.json. Only official provider HTTPS hosts are
accepted. The credential is never printed or stored in experiment logs. A
mode-0600 temporary env file passes it to WASIX and is deleted after execution.
The existing global Claude settings are not changed. The model request uses
explicit glm-5.3, without the Claude-specific [1m] context suffix. Each response
model ID is checked and recorded in per-turn metadata.

Study protocol
See artifact/result/ipdps_glm53/study_protocol.json. The first ten SWE-bench Lite
test tasks are a fixed convenience subset, not representative accuracy data.
Each runtime attempts each task once with the same 24-call ceiling, 8192 output
tokens/call, temperature 1, and high reasoning effort. An initial 12-call
integration pilot is preserved and excluded from the main cohort. The final
allowed turn asks for a patch. No retries are hidden. Per-task cloud trajectories
can differ, so elapsed times are whole-client observations, not a causal estimate
of Wasm overhead. Both clients may run concurrently; model-service time is
recorded separately. Calls use the user's configured GLM quota/API credits.

agent.cjs offers list_files and read_file, operates at the task base commit,
and emits a unified patch. It does not execute repository code or tests during
inference. Gold patches, test patches, and evaluator data are never exposed to
its tools. The official evaluator runs separately in Docker. Patch generation,
patch applicability, tests completed, and issue resolved are different outcomes.

Run a cohort (output must not exist):
  python artifact/node_wasix/run_swebench.py --provider zhipu --model glm-5.3 \
    --runtime native --limit 10 --max-turns 24 --infer --output /tmp/glm-native
  python artifact/node_wasix/run_swebench.py --provider zhipu --model glm-5.3 \
    --runtime wasix --limit 10 --max-turns 24 --infer --output /tmp/glm-wasix
Omit --infer to prepare base-commit checkouts without model calls.

Official grading
The installed environment is artifact/tools/swebench-venv, SWE-bench 5.0.2.
Pinned dependencies are in artifact/result/ipdps_glm53/evaluator_requirements.txt.
The current SWE-bench/SWE-bench_Lite evaluation dataset includes Docker image
names and eval scripts; its first ten task identities/base commits/issue texts
match the original princeton-nlp inference subset. Evaluation records are kept
outside inference directories. Example:
  artifact/tools/swebench-venv/bin/python -m swebench.harness.run_evaluation \
    --dataset_name SWE-bench/SWE-bench_Lite \
    --predictions_path /tmp/glm-native/predictions.jsonl \
    --instance_ids astropy__astropy-12907 --max_workers 1 \
    --run_id mvvm-glm53-native-unique-id
Use a unique run_id for each prediction set. The per-instance report.json,
not the process return code, determines whether the issue was resolved.
https://www.swebench.com/SWE-bench/guides/evaluation/

Earlier local-runtime measurements (separate cohort)
- node.wasm: 112,379,740 bytes; SHA256
  3e0b4c9f9c258fef4ecf522bf86c42844d50368138abb86d5c2700775cf84a1d.
- Wasmer 7.4.2 / Cranelift versus host Node v22.22.1. Module: v25.0.0-pre.
- Three workloads: JSON/message construction, simple arithmetic, file reads.
- Ten randomized measured blocks and an excluded warm-up per configuration.
  Warm compiler cache, fresh processes, required output checksums.
- A two-request offline HTTP/tool fixture is a protocol test, not inference.
- All these original records remain in artifact/result/ipdps_node_wasix.

Compatibility limits
- Current MVVM_checkpoint fails to instantiate the supplied Node module;
  these GLM experiments run through Wasmer, with no migration/checkpoint claim.
- Math.imul is unsupported despite exit status zero. An overflow/shift probe
  gives different answers across runtimes. Both failure records are preserved.
- A Node checkpoint would not capture remote API state or external test containers.
