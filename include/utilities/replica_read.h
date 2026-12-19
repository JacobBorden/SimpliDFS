#pragma once

#include "utilities/client.h"
#include "utilities/message.h"
#include <charconv>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace simplidfs {

/// Thread-safe. Accept host:port only when the entire port is in range.
inline std::optional<std::pair<std::string, int>>
parseReplicaEndpoint(const std::string &address) {
  const auto separator = address.find(':');
  if (separator == std::string::npos || separator == 0 ||
      address.find('\0') != std::string::npos)
    return std::nullopt;

  const auto *end = address.data() + address.size();
  int port = 0;
  const auto [parsedEnd, error] =
      std::from_chars(address.data() + separator + 1, end, port);
  if (error != std::errc{} || parsedEnd != end || port <= 0 || port > 65535)
    return std::nullopt;

  return std::pair{address.substr(0, separator), port};
}

inline std::string receiveReadFrame(Networking::Client &client) {
  const auto bytes = client.Receive();
  // A complete zero-length frame leaves the connection open. A partial
  // header or payload also returns no bytes, but closes the connection.
  if (!client.IsConnected())
    throw std::runtime_error("node disconnected before completing read reply");
  return {bytes.begin(), bytes.end()};
}

struct ReplicaNotFound : std::runtime_error {
  ReplicaNotFound() : std::runtime_error("replica not found") {}
};

enum class ReadPolicy { RequireStatus, AllowLegacy };

/// Thread-safe. Each request owns its connection and returns only complete
/// frames.
inline std::string readReplica(const std::string &ip, int port,
                               const std::string &filename, ReadPolicy policy,
                               uint32_t uid = 0) {
  Message request;
  request._Uid = uid;
  request._Filename = filename;
  request._Type = MessageType::ReadReplica;
  {
    Networking::Client client(ip.c_str(), port);
    if (client.Send(Message::Serialize(request).c_str()) < 0)
      throw std::runtime_error("could not send replica read request");
    const auto status = receiveReadFrame(client);
    if (status == "OK")
      return receiveReadFrame(client);
    if (status == "ENOENT")
      throw ReplicaNotFound{};
    if (policy != ReadPolicy::AllowLegacy || status != "Unknown request type.")
      throw std::runtime_error(
          "replica read failed or returned invalid status");
  }

  // Only an explicit unsupported-operation response permits a legacy retry.
  // A legacy peer cannot distinguish these two errors from identical bytes.
  request._Type = MessageType::ReadFile;
  Networking::Client legacy(ip.c_str(), port);
  if (legacy.Send(Message::Serialize(request).c_str()) < 0)
    throw std::runtime_error("could not send legacy read request");
  auto data = receiveReadFrame(legacy);
  if (data == "Error: File not found." || data == "Access denied")
    throw std::runtime_error("ambiguous legacy read reply");
  return data;
}

} // namespace simplidfs
