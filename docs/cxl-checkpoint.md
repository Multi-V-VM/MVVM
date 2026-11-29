# CXL checkpoint streams

MVVM's CXL stream writes the `reflection codec` checkpoint directly into one shared
mapping. During restore, `read_view()` makes WAMR's linear memory a span over
those same bytes. The app heap is represented as an offset and length inside
linear memory, so it is not serialized or allocated a second time.

Two hardware layouts are supported:

- CXL memory already onlined by firmware as a System-RAM NUMA node. MVVM uses
  `memfd_create`, `MAP_SHARED`, and `mbind` and never creates a DAX device.
- A filesystem-DAX file. This remains available for machines that deliberately
  configured a DAX region.

Use the NUMA path when `numactl --hardware` already shows the CXL capacity as a
memory-only node. Binding only the checkpoint mapping is more precise than
starting the whole VM with `numactl --membind`: ordinary VM allocations stay
under their existing policy, while the shared checkpoint is forced onto CXL.

## Build and functional fork test

```sh
cmake -S . -B build-cxl \
  -DMVVM_ENABLE_CXL=ON \
  -DMVVM_BUILD_TEST=ON \
  -DMVVM_ENABLE_TENSOR_WASM_JIT=OFF
cmake --build build-cxl --target mvvm_cxl_fork_stream_test -j
ctest --test-dir build-cxl -R mvvm_cxl_fork_stream --output-on-failure
```

Without an argument the test uses `memfd_create` only to validate the fork and
`MAP_SHARED` behavior on machines without CXL. This mode never reports itself
as hardware CXL.

For CXL exposed as System RAM, first identify the memory-only node and then run
a large checkpoint. This does not create, reconfigure, format, or mount DAX:

```sh
numactl --hardware
./build-cxl/mvvm_cxl_fork_stream_test \
  --numa-node 1 \
  --memory-bytes 536870912
```

The NUMA backend pre-populates its reusable shared mapping on the selected node
before checkpoint timing begins. The child verifies the physical page location
with `move_pages`, restores the linear-memory span without copying it, and
proves sharing by mutating a byte that the parent observes.

To run the same test on real filesystem-DAX storage:

```sh
./build-cxl/mvvm_cxl_fork_stream_test /mnt/daxfs/mvvm-test.cxl
```

The filesystem-DAX path is strict: MVVM requires `STATX_ATTR_DAX` and maps with
`MAP_SHARED_VALIDATE | MAP_SYNC`. A normal ext4/tmpfs file is rejected rather
than silently treated as CXL.

## Checkpoint and restore commands

Choose a capacity large enough for the whole serialized VM state:

```sh
MVVM_checkpoint --target app.wasm \
  --cxl-file /mnt/daxfs/app.cxl \
  --cxl-capacity 4294967296

MVVM_restore --target app.wasm \
  --cxl-file /mnt/daxfs/app.cxl
```

The `ReadStream` or owning WAMR process must retain the mapping for the full
lifetime of the restored execution environment because its linear-memory span
points into that mapping.

## Memory-path experiment for the IPDPS draft

The fork test also accepts `--copy-restore`, `--producer-cpu N`, and
`--consumer-cpu N`. The copy mode uses the same serialized descriptor and bytes,
but allocates an uninitialized private buffer before copying linear memory.
Both modes compare every restored byte and validate the heap alias; the NUMA
mode checks 32 sampled pages. A child mutation must be visible through the
shared view only in view mode.

`artifact/run_cxl_memory_path.py` collects randomized blocks of DRAM/CXL and
view/copy configurations, plus a CXL prepopulation ablation. It saves every
invocation, placement check, checksum, timing, and observed host load. It refuses
to overwrite an existing run and stops on a failed measurement.

```sh
python3 artifact/run_cxl_memory_path.py \
  --binary build-cxl/mvvm_cxl_fork_stream_test \
  --output artifact/result/cxl_memory_path_fresh
```

Inspect the node and CPU topology before selecting the arguments. Defaults are
the evaluated host's nodes 0/1 and producer/consumer CPUs 2/4. The runner binds
private allocations to node 0, while the checkpoint mapping has its own policy.

`restore_ms` measures descriptor decoding and memory-instance reconstruction;
`first_touch_ms` reads one byte per 4 KiB page afterward. `handoff_ms` starts at
serialization and ends after that touch pass, including consumer polling and
scheduling. `region_setup_ms` is excluded from it. The separate byte-sum scan is
not a STREAM bandwidth test. Source setup and `fork` are outside the handoff
interval. No AOT code, portable call frames, WASI resources, independent host
mapping, or distributed ownership service is exercised by this microbenchmark.

The September 30 run contains 600 measured cases and 20 warmups under
`artifact/result/ipdps_cxl_20260930/runs`. An earlier exploratory directory uses
a zero-initialized copying buffer and is excluded from the paper. Build flags,
source/binary hashes, and hardware evidence accompany the final data.

The current System-RAM stream is shared through an inherited `memfd` in this
test. Independent processes need an explicit descriptor transfer mechanism;
separate hosts need a real shared/reassigned physical extent. Ordinary files,
same-host mappings, and DAX attributes alone do not establish a multi-host CXL
pool or persistent recovery.
