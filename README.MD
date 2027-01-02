# SimpliDFS

SimpliDFS is a distributed file system project designed to manage files across multiple nodes. The system includes components for metadata management, file operations, message handling, and will soon include network communication between nodes for efficient file distribution and fault tolerance.

## Private two-host trial

The [private replica pilot](docs/private_pilot.md) exercises the metaserver,
two storage nodes and a real FUSE mount in separate Linux networks. It tests
checkpointed writes, restart recovery, lost acknowledgements and replacement
of a failed node. Use the isolated synthetic runner before considering a host
trial. The profile requires an existing authenticated private transport on
separate machines. The ordinary invocation keeps three replicas.

## Features

### 1. Metadata Management
- Manages file metadata using `MetadataManager`.
- Tracks file distribution and node associations.
- Thread-safe methods to add, retrieve, and remove metadata.
- Manages a registry of active storage nodes.
- Persists metadata (file locations, node registry) to disk to ensure durability across metaserver restarts.

### 2. File System Operations
- Implements basic file operations: `createFile()`, `writeFile()`, and `readFile()`.
- Supports file deletion, propagating changes to relevant nodes.
- Integrated with `MetadataManager` to keep metadata in sync with file operations.

### 3. Message Handling
- Uses a `Message` structure and `MessageType` enum to facilitate communication.
- `SerializeMessage()` and `DeserializeMessage()` are now static methods of the `Message` class.
- Metadata operations now notify nodes of updates.

### 4. Node Management
- Nodes can register with the metaserver.
- A heartbeat mechanism allows nodes to report their status and helps the metaserver detect failures.

### 5. Fault Tolerance (Conceptual)
- Implements a replication strategy during file creation to distribute multiple copies of files across available live nodes.
- Includes logic to detect node failures (via heartbeats) and identify files needing re-replication.
- Note: Actual network communication for data transfer (including initial replication and re-replication) now utilizes the integrated networking library.
- Default replication factor is **3** and block writes are replicated to all replicas.
- Each storage node runs a background verifier thread that checks file hashes and heals corrupted replicas by fetching a clean copy from peers.

## Current Progress
- Significant progress has been made on core distributed file system logic:
- Robust metadata management with persistence.
- Node registration and liveness tracking (heartbeats).
- Fault tolerance framework including file replication strategy, detection of node failures, and automatic re-replication.
- File deletion support.
- Initial code refactoring (messaging system) and comprehensive Doxygen documentation for key components.
- Network communication between nodes and the metaserver is handled by the integrated networking library.

## TODO List
- **Networking Integration**: Completed. The networking library is now integrated directly into the project source (`src/client.h`, `src/server.h`) and is used by metaserver and node components.
- **Node Management**: Core logic implemented (registration/heartbeat complete). Further enhancements for dynamic node property updates could be considered.
  - **Fault Tolerance**: Replication and re-replication are implemented via the networking library. Full end-to-end testing with a live networking layer is pending.
- **Metadata Persistence**: Complete.
- **Extended Operations**:
    - File deletion: Complete.
    - Concurrency testing: Conduct rigorous concurrency testing (initial review and test ideas documented).
- **Testing and Documentation**:
    - Expand unit tests for all major components.
    - Doxygen documentation: Initial comprehensive documentation for core modules complete.
- **File Encryption**: Implement file encryption for data at rest.

## Getting Started
### Prerequisites
- CMake 3.10 or later.
- A C++ compiler (e.g., GCC or Clang).
- Google Test for unit testing.
- FUSE 3 (libfuse) installed with static libraries (`libfuse3-dev` or built from source).
- c-ares development headers (`libc-ares-dev` or `c-ares-devel`).
- Root privileges or the `fusermount` utility to mount the filesystem.

### Build Instructions
1. Clone the repository:
   ```sh
   git clone https://github.com/JacobBorden/SimpliDFS.git
   cd SimpliDFS
   ```
2. Run the setup script to install dependencies (it ensures Protobuf
   3.21.12 is installed, building from source if another version is
   present):
   - On Debian/Ubuntu systems:
     ```sh
     ./setup_dependencies.sh
     ```
   - On openSUSE systems:
     ```sh
     ./setup_dependencies_opensuse.sh
     ```
3. If you built a previous revision, remove the old `build` directory and any
   generated protobuf headers to avoid mixing versions:
   ```sh
   rm -rf build include/grpc/proto
   ```
4. Verify your `protoc` version is exactly 3.21.12:
   ```sh
   protoc --version
   ```
5. Create a build directory and run CMake:
   ```sh
   mkdir build && cd build
   cmake ..
   make
   ```
6. Run the tests:
   ```sh
   ./test/SimpliDFSTests
   ```
   For more detailed testing instructions, see `TESTING_GUIDE.md`.

### Optional: Fuzz Testing
SimpliDFS includes fuzzers built with libFuzzer to stress test core components.
To build them, configure the project with the `BUILD_FUZZING` option enabled and
use Clang:

```sh
cmake -B build -S . -DBUILD_FUZZING=ON -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build
```

The resulting fuzzer executables are located in `build/tests/`. Refer to
`TESTING_GUIDE.md` for usage details.

### Running the Metaserver
Start the metaserver on port `50505` with TLS enabled:

```sh
./metaserver 50505 --cert certs/metaserver.crt --key certs/metaserver.key --ca certs/ca.crt
```

### Running a Node
After building, you can start a storage node with:

```sh
./node <NodeName> <Port> <MetaserverAddress> <MetaserverPort> [--cert CERT] [--key KEY] [--ca CA]
```

For example, to run a node named `NodeA` on port `60010` that connects to a
metaserver running on `127.0.0.1` port `50505` with TLS enabled:

```sh
./node NodeA 60010 127.0.0.1 50505 --cert certs/NodeA.crt --key certs/NodeA.key --ca certs/ca.crt
```

### Snapshot CLI Example
The `snapshot` command lets you capture the current state of the in-memory file
system and restore it later.  Rolling back a corrupted file takes only a few
steps:

```sh
# 1. Capture a snapshot of the healthy state
./simpli_fuse_adapter snapshot create clean

# 2. Restore after corruption
./simpli_fuse_adapter snapshot checkout clean

# 3. Inspect changes relative to the snapshot
./simpli_fuse_adapter snapshot diff clean
```

## Contributing
Feel free to contribute to the project by opening issues, submitting pull requests, or suggesting new features.

## License
This project is licensed under the MIT License. See [LICENSE](LICENSE) for details.

## Chaos Testing
The `tests/chaos_kill_node.sh` script simulates node failures by randomly killing
an edge node every five minutes for two hours. The script now deploys the node
with the bundled Ansible role, runs latency benchmarks and queries the
Prometheus metrics endpoint to calculate a simple availability SLA.
Use this after launching the metaserver to evaluate replication healing and
performance.

## Security
SimpliDFS relies on a cluster-wide encryption key. Set the
`SIMPLIDFS_CLUSTER_KEY` environment variable on every node before starting the
metaserver or storage nodes to ensure they share the same key. If the variable
is unset, the `KeyManager` automatically generates a random key at startup. The
value must be a 64-character hex string (32 bytes) when provided. Example:

```sh
export SIMPLIDFS_CLUSTER_KEY=$(openssl rand -hex 32)
```

If this variable is missing or malformed, each process generates a new random
key, preventing other nodes from decrypting its data. See
[SECURITY.md](SECURITY.md) for details.

TLS certificates for development can be created with `scripts/generate_node_cert.sh`.
See [docs/key_rotation.md](docs/key_rotation.md) for instructions on rotating the cluster key.

## Documentation
Additional design documents can be found in the [docs](docs/) directory. The [docs/overview.md](docs/overview.md) file provides a high-level architecture summary, the [docs/gcp_ci_cd.md](docs/gcp_ci_cd.md) guide covers deployment on Google Cloud, and API reference pages can be generated with Doxygen:

```sh
doxygen docs/Doxyfile
```

The generated HTML documentation will be placed in `docs/doxygen/html`.
