#pragma once

#include <QObject>
#include <QString>
#include <memory>

struct CThostFtdcDepthMarketDataField;

// One independent, read-only MdApi session. All public methods run on the
// owning Qt thread. The desired symbol can change while an ACK is pending.
class MarketSession final : public QObject {
  Q_OBJECT
public:
  enum class State { Offline, Connecting, Ready, Subscribing, Waiting, Live, Unsubscribing, Stale, Error };
  explicit MarketSession(QObject* parent);
  ~MarketSession() override;
  void start(const QString& tradingDay, bool replay = false, bool partial = false);
  // In replay mode pass a confirmed core snapshot through the MdApi.
  void replayDepth(const CThostFtdcDepthMarketDataField& row);
  void stop();
  void subscribe(const QString& instrumentID);
  void unsubscribe();
  State state() const { return state_; }
  QString requested() const { return requested_; }
  QString errorText() const { return error_; }
  // Borrowed until the next change. No quote is exposed while switching.
  const CThostFtdcDepthMarketDataField* depth() const;
signals:
  void changed();
private:
  class Link;
  std::unique_ptr<Link> link_;
  State state_ = State::Offline;
  QString requested_, error_;
};
