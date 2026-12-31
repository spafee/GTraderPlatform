#pragma once
#include <QByteArray>
#include <QString>

// Configure both channels together. Even a missing/invalid port must never
// turn a requested remote session into a new local trading book.
namespace fronts {
inline bool remote() {
  return qEnvironmentVariableIsSet("GTRADER_TRADE_PORT") ||
         qEnvironmentVariableIsSet("GTRADER_MD_PORT");
}
inline QByteArray address(const QByteArray& mode) {
  if (!remote()) return "sim://" + (mode == "md" ? QByteArray("offline") : mode);
  const auto td = qgetenv("GTRADER_TRADE_PORT");
  const auto md = qgetenv("GTRADER_MD_PORT");
  for (const auto& port : {td, md}) {
    const auto n = port.toUShort();
    if (!n || QByteArray::number(n) != port) return "invalid";
  }
  if (td == md) return "invalid";
  return "gt://127.0.0.1:" + (mode.startsWith("md") ? md : td) + "/" + mode;
}
}  // namespace fronts
