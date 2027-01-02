# Testing Guide for SimpliDFS

This guide provides information on running different types of tests included in the SimpliDFS project, with special attention to tests requiring specific runtime environments.

## Standard Unit and Integration Tests (GTest)

Most unit and integration tests are built into the `SimpliDFSTests` executable located in the `build/tests/` directory after compilation. These can be run using CTest from the `build` directory:

```bash
cd build
ctest --output-on-failure -VV
```

For debugging specific GTest cases with GDB, refer to the "Debugging with GDB" section below.

### Concurrency Tests

The `concurrency_tests` target exercises thread safety in the `MetadataManager`.
It launches multiple `std::thread` workers that create and delete files,
register nodes, send heartbeats and run dead-node checks concurrently.
The test is compiled into `SimpliDFSTests` and runs with the rest of the
unit tests via CTest.

## Replica creation

Run `ctest --test-dir build -R 'IntegrationTest|MetadataManagerTest.Create|RollbackOnPartial' --output-on-failure`.
CMake stages the test RBAC policy in the test working directory. The loopback
integration cases exercise three real node handlers with disposable data.

A create publishes metadata only after three distinct registered addresses
confirm a new file with the exact requested name. With no confirmations the
manager returns `ERR_NO_REPLICA`. With partial confirmation or a changed
registration it returns `ERR_INSUFFICIENT_REPLICA` and attempts deletion at
only the original addresses that confirmed creation. An existing file is
never a positive acknowledgement. The rollback test verifies that its binary
contents survive while the two new replicas disappear.

Rollback is best effort. A lost create reply may leave an unlisted file.
A denied delete or an older node that disconnects without a delete reply
leaves cleanup unconfirmed. Inspect the original nodes before retrying.
The per-path lock coordinates operations in one metaserver. These replies
establish neither cross-server ordering nor persistence across a crash.

## Metaserver checkpoint failures

Run `ctest --test-dir build -R 'MetadataCheckpointTest|SaveLoadMetadataWithModesAndSizes' --output-on-failure`
on Linux. Short writes to either file and invalid destinations must leave the
previous pair readable. A failed save throws, remains dirty for retry and
causes exit 1 if the final shutdown save fails. A successful save clears only
the dirty state it captured. Existing readers retain the prior inode.

Use distinct regular files in stable private directories. Under the metadata
lock the metaserver stages and syncs both owner-only files in the existing
text formats. It replaces and directory-syncs the registry first, then the
file metadata. Each replacement is atomic. A failure between renames can
leave a newer registry with older file metadata. A directory sync failure
leaves the replacement visible and its persistence unconfirmed. These saves
do not coordinate replica snapshots or make client sync successful.

### Metaserver restore

Run the checkpoint tests above and include
`LoadNodeRegistrySkipsOutOfRangeTimestamps` in the CTest filter. At startup,
two absent files permit first boot. A missing peer, nonregular file, alias,
read error or malformed record stops the metaserver with exit 1 before it
serves requests. Keep both originals for diagnosis and restore a known good
pair together. Loading stages all five maps under the metadata lock, so allow
memory for both old and incoming state. A failure preserves the live maps
and pending save status.

Records must end in LF or CRLF. Two-field and four-field file records still
load without a hash. Mode and size are unsigned decimal values. Registry
timestamps outside the platform time range still skip the affected node.
The metaserver returns `EINVAL` for create names and rename destinations that
are empty or contain a pipe, CR, LF or NUL. It checks before contacting
replicas or moving metadata. Commas and literal percent sequences in file
names survive checkpoint restore. Node IDs also exclude commas. A registry
field that cannot be represented still prevents checkpoint publication.

The mounted `--checkpoint` probe below also tries create and rename with a pipe,
CR and LF before the first overwrite. Each must return `EINVAL`, leave the
destination absent and preserve the seed bytes. The direct manager tests
cover empty names and embedded NULs, which cannot be passed as FUSE names.
These checks leave the checkpoint format and write acknowledgement unchanged.

Empty files are valid. Truncation at a record boundary, loss of both files
and mixed generations can remain undetectable. A successful load establishes
neither freshness nor replica availability. Run the mounted recovery probe
below to check actual bytes after periodic saves.

## Node checkpoint replacement

Run `ctest --test-dir build -R 'NodeCheckpointTest|SaveLoadState' --output-on-failure`
on Linux. A child with an eight-byte file size limit forces a partial write.
The save must fail, leave the previous YAML readable and allow a later retry.
A successful replacement must preserve binary data and attributes while an
existing reader still sees the complete previous file.

Use a regular checkpoint file in a private, stable directory. The node writes
a new owner-only file alongside it, syncs and closes the file, renames it over
the checkpoint and syncs the directory. This requires space for both versions
and replaces the inode, so existing permissions and hard links do not carry
over. Symlink targets are rejected. Failure after rename leaves the new
version visible with persistence unconfirmed. Abrupt termination before
rename can leave an unused temporary file.

On startup only a missing checkpoint permits first boot. A failed restore
exits with status 1 before starting the server, registering or saving. Keep
the original file for diagnosis and retry with a known good checkpoint.
The loader stages files and attributes together. It requires one YAML map
with a `files` map and optional `xattrs` map, unique entries and the four
read attributes for nonempty stored bytes. It rejects links and nonregular
files. I/O and structural failures return false. Parser and Base64 errors
can throw. Neither failure replaces the live files or attributes.

The legacy writer produces zero bytes for an empty node, so complete
truncation is indistinguishable from a valid empty checkpoint. A valid
subset of files can also parse. This check does not verify file contents,
the cluster key or checkpoint freshness. Reads still perform their usual
integrity checks. Restore needs memory for the previous and staged states
plus the encoded document.

The node logs a failed periodic save to stderr and the node log and retries
at the next 30-second interval. SIGTERM and SIGINT request one final save
after any active save finishes. A failed final save reports an error and
exits with status 1, even if rename already made the new file visible. A
successful final save exits with status 0 despite earlier periodic errors.
This status covers the local checkpoint only. It does not drain incoming
requests or confirm the metadata version, other replicas or a client write.

Run the daemon regression on Linux with Python 3, iproute2 and user
namespaces enabled. It uses a temporary directory and key, a private
loopback network and no metaserver. Allow two checkpoint intervals.

```bash
cmake --build build --target node
unshare -Urnmpf --mount-proc --kill-child python3 tests/node_checkpoint_status.py build/node
```

## Checkpointed private pilot

Run the [isolated two-host trial](docs/private_pilot.md) for positive FUSE
file sync, process restart, heartbeat recovery and verified replacement.
The runner uses two network namespaces and one disposable mount. It records
application and virtual-link bytes in each direction. Its synthetic TLS
credentials disappear when the test exits. The separate `returning.py` test
covers a full 64 KiB file, a conflicting spare and the return of the original
node. Each test measures its own transfer total.

## Mounted read failover after restart (default profile)

Run this opt-in test from the source root on Linux with Python 3, FUSE 3,
access to /dev/fuse, iproute2 and unprivileged user namespaces enabled.
The runner uses util-linux unshare to isolate processes, networking and
mounts. It copies the binaries into a private tmpfs and uses a new disposable
cluster key for each run. The same key is reused at restart.

```bash
cmake --build build --target metaserver node simpli_fuse_adapter
python3 tests/fuse_sync_recovery/run.py build --expect-unsupported
python3 tests/fuse_sync_recovery/run.py build --checkpoint
```

A successful write confirms the metaserver reply. Replica copies are best
effort and periodic snapshots may still contain older data. The adapter
returns `EOPNOTSUPP` for file `fsync` and `fdatasync` until a request can
confirm persistence of both the metadata and the recoverable file contents.
Applications must treat this error as a failed sync.

Both modes save a binary seed on three nodes, overwrite it with different
bytes of the same length, kill the primary and remaining processes, then
restart on a fresh mount with only the other two nodes.

- `--expect-unsupported` requires repeated calls to both sync operations on
  the writing descriptor to fail with `EOPNOTSUPP`. After immediate process
  loss the test reports whether the seed or overwrite survived. Only an
  exact version with correct EOF is allowed. Losing the overwrite after a
  refused sync demonstrates why a write reply cannot guarantee recovery.
- `--checkpoint` skips sync and waits for the metadata content ID and all
  three snapshots to change. Read-only opens must return the overwrite
  and EOF, including with just the last replica left. Write-capable opens
  must fail without the primary. With no replicas, read-only opens must fail.

Run without either flag for the strict durability gate. It requires successful
`fsync` followed by exact recovery of the overwrite after immediate process
loss. The default profile refuses sync. Neither control proves power-loss safety,
key recovery or repair.

## Fuzz Testing

Fuzz testing (fuzzing) is a software testing technique that involves providing invalid, unexpected, or random data as input to a program. The goal is to identify vulnerabilities, crashes, or assertion failures that might not be found by traditional unit tests. This project uses libFuzzer, integrated with the Clang compiler, for fuzz testing.

### Building Fuzzers

To build the fuzz targets, you need to have Clang installed and configure the project with the `BUILD_FUZZING` CMake option enabled.

1.  **Prerequisites**:
    *   Clang and LLVM (typically `clang` and `llvm` packages).
    *   Ensure your system has the necessary development tools for C++ compilation.

2.  **Configuration**:
    Navigate to the project's root directory and run CMake with the following options:
    ```bash
    cmake -B build -S . -DBUILD_FUZZING=ON -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
    ```
    This command configures the build in the `build` directory, enables fuzzing, and sets Clang as the compiler.

3.  **Compilation**:
    Build the project as usual:
    ```bash
    cmake --build build
    # Alternatively, if you prefer make:
    # cd build && make -j$(nproc)
    ```

4.  **Fuzzer Binaries**:
    The compiled fuzzer executables will be located in the `build/tests/` directory (e.g., `build/tests/message_fuzzer`, `build/tests/blockio_fuzzer`, etc.).

### Running Fuzzers Locally

Once built, you can run individual fuzzers directly. Each fuzzer takes libFuzzer-specific command-line options and optional corpus directories.

1.  **Basic Command Structure**:
    ```bash
    ./build/tests/<fuzzer_name> [libFuzzer_options] [corpus_directory_1] [corpus_directory_2] ...
    ```

2.  **Example**:
    To run the `message_fuzzer` for 60 seconds with a memory limit of 1GB, using an existing corpus and saving new interesting inputs to it:
    ```bash
    # Create a corpus directory if it doesn't exist
    mkdir -p ./corpus/message_fuzzer_corpus
    ./build/tests/message_fuzzer -max_total_time=60 -rss_limit_mb=1024 ./corpus/message_fuzzer_corpus
    ```

3.  **Common libFuzzer Options**:
    *   `-max_total_time=<seconds>`: Run for a maximum of `<seconds>`.
    *   `-rss_limit_mb=<megabytes>`: Limit memory usage.
    *   `-timeout=<seconds>`: Timeout for a single run (useful for detecting hangs).
    *   `-print_final_stats=1`: Print detailed statistics at the end.
    *   `[corpus_directories]`: One or more directories. The fuzzer reads initial inputs from these, and saves new interesting inputs (that expand coverage) back into the first directory.

4.  **Crash Artifacts**:
    If a fuzzer finds a crash, it will save the input that caused the crash into a file in the current working directory (or as specified by `-artifact_prefix`). These files are typically named `crash-<hash>`, `leak-<hash>`, or `timeout-<hash>`.

5.  **Corpus**:
    A corpus is a collection of input files that the fuzzer uses as a starting point. Maintaining a good corpus is crucial for effective fuzzing. The fuzzer will generate new inputs based on the initial corpus and add any coverage-increasing inputs back to the (first) corpus directory.

### GitHub Action for Fuzz Testing

The project includes a GitHub Action workflow defined in `.github/workflows/fuzz_testing.yml` that automates fuzz testing.

*   **Triggers**: The workflow runs automatically on every push to the `main` branch and on every pull request targeting `main`.
*   **Process**:
    1.  Checks out the code.
    2.  Installs Clang.
    3.  Configures CMake with `-DBUILD_FUZZING=ON` and Clang.
    4.  Builds all fuzz targets.
    5.  Runs each discovered fuzzer (executables ending in `_fuzzer` in `build/tests/`) for a short duration (currently ~1 minute per fuzzer).
*   **Artifacts**: If any fuzzer run results in a crash, the workflow uploads the crashing input(s) as build artifacts named `fuzz-artifacts`. These can be downloaded from the "Summary" page of the GitHub Actions run. This helps in reproducing and debugging the issue.

The "Debugging with GDB" section below can be adapted if you need to debug a crash found by a fuzzer. You would typically run the fuzzer executable with the crashing input file as an argument:
```bash
gdb ./build/tests/<fuzzer_name>
(gdb) run <path_to_crashing_input_file>
```

## Debugging with GDB

### GTest Executable (`SimpliDFSTests`):

1.  **Build in Debug Mode:** (See above)
2.  **Navigate to Test Executable:**
    ```bash
    cd build/tests/
    ```
3.  **List Tests (Optional):**
    ```bash
    ./SimpliDFSTests --gtest_list_tests
    ```
4.  **Run Specific Test under GDB:**
    ```bash
    gdb ./SimpliDFSTests
    ```
    Inside GDB:
    ```gdb
    run --gtest_filter=TestSuiteName.TestName
    ```
    *(Replace `TestSuiteName.TestName` with the actual test name, e.g., `NetworkingTest.ServerShutdownWithActiveClients`)*


This structured approach should help in effectively running and debugging all types of tests within the project.
