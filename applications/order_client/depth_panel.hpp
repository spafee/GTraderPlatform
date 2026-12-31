#pragma once
#include "market_session.hpp"
#include <QElapsedTimer>
#include <QFrame>
#include <QTimer>
#include <array>

class QLabel;
class QPushButton;
class TradingSession;

// Displays one symbol. Only a matching MdSpi push can populate the ladder,
// including when the user selects the order desk's own simulation book.
class DepthPanel final : public QFrame {
public:
  DepthPanel();
  void bind(TradingSession* session);
  void select(const QString& symbol);
private:
  class SizeBar;
  void open(bool subscribe);
  void pollBook();
  void updateFeed();
  void drawDepth(const CThostFtdcDepthMarketDataField* row);

  MarketSession market_{this};
  TradingSession* trader_{};
  QString symbol_ = "TEST99";
  QPushButton *toggle_, *core_;
  QLabel *status_, *instrument_, *time_, *last_, *volume_;
  std::array<QLabel*,10> prices_{};
  std::array<SizeBar*,10> sizes_{};
  QTimer polling_;
  QElapsedTimer sent_;
  int request_{};
};
