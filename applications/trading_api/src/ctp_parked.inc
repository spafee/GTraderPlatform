  // Manual, offline staging only. No automatic activation or matching.
  REQUEST(ParkedOrderInsert, ParkedOrder)
  REQUEST(ParkedOrderAction, ParkedOrderAction)
  REQUEST(QryParkedOrder, QryParkedOrder)
  REQUEST(QryParkedOrderAction, QryParkedOrderAction)
  REQUEST(RemoveParkedOrder, RemoveParkedOrder)
  REQUEST(RemoveParkedOrderAction, RemoveParkedOrderAction)

  std::deque<CThostFtdcParkedOrderField> parkedOrders;
  std::deque<CThostFtdcParkedOrderActionField> parkedActions;
  Id nextParkedId{};

  template<class T> static auto& parkedKey(T& r) {
    if constexpr (requires { r.ParkedOrderID; }) return r.ParkedOrderID;
    else return r.ParkedOrderActionID;
  }
  template<class T, class Callback>
  void park(std::deque<T>& rows, T& r, int id, Error e, Callback callback) {
    // IDs are shared across both sets and never recycled after deletion.
    if (e == Error::Ok && (rows.size() == 256 || nextParkedId == 999999999999ULL))
      e = Error::Capacity;
    auto err = info(e);
    r.Status = 0;
    r.ErrorID = err.ErrorID;
    put(r.ErrorMsg, readField(err.ErrorMsg));
    if (e == Error::Ok) {
      put(parkedKey(r), std::to_string(++nextParkedId));
      put(r.ExchangeID, exchange);
      put(r.InstrumentID, instrument);
      put(r.UserID, account);
      r.UserType = THOST_FTDC_UT_Investor;
      r.Status = THOST_FTDC_PAOS_NotSend;
      rows.push_back(r);
    }
    (spi->*callback)(&r, &err, id, true);
  }
  void handle(CThostFtdcParkedOrderField& r, int id) {
    auto e = validateOrder(r);
    if (e == Error::Ok && r.ParkedOrderID[0]) e = Error::InvalidOrder;
    if (e == Error::Ok) {
      put(r.AccountID, account);
      put(r.CurrencyID, currency);
      for (const auto& row : parkedOrders)
        if (number(readField(row.OrderRef)) == number(readField(r.OrderRef))) e = Error::DuplicateRef;
    }
    park(parkedOrders, r, id, e, &CThostFtdcTraderSpi::OnRspParkedOrderInsert);
  }
  void handle(CThostFtdcParkedOrderActionField& r, int id) {
    auto e = validateAction(r);
    if (e == Error::Ok && r.ParkedOrderActionID[0]) e = Error::InvalidOrder;
    if (e == Error::Ok) {
      // Normalize both supported cancel identities before checking duplicates.
      auto* target = find(number(r.OrderSysID[0] ? readField(r.OrderSysID) : readField(r.OrderRef)));
      if (!target) e = Error::UnknownOrder;
      else if (!target->VolumeTotal || target->OrderSubmitStatus != THOST_FTDC_OSS_Accepted)
        e = Error::NotCancellable;
      else {
        put(r.OrderRef, readField(target->OrderRef));
        put(r.OrderSysID, readField(target->OrderSysID));
        r.FrontID = target->FrontID;
        r.SessionID = target->SessionID;
        for (const auto& row : parkedActions)
          if (readField(row.OrderSysID) == readField(r.OrderSysID)) e = Error::DuplicateRef;
      }
    }
    park(parkedActions, r, id, e, &CThostFtdcTraderSpi::OnRspParkedOrderAction);
  }
  template<class Rows, class T, class Callback>
  void queryParked(const Rows& rows, const T& r, int id, Callback callback) {
    query(rows, [&](const auto& row) {
      return matches(readField(r.ExchangeID), readField(row.ExchangeID)) &&
             matches(readField(r.InstrumentID), readField(row.InstrumentID));
    }, callback, scope(r), id);
  }
  void handle(CThostFtdcQryParkedOrderField& r, int id) {
    queryParked(parkedOrders, r, id, &CThostFtdcTraderSpi::OnRspQryParkedOrder);
  }
  void handle(CThostFtdcQryParkedOrderActionField& r, int id) {
    queryParked(parkedActions, r, id, &CThostFtdcTraderSpi::OnRspQryParkedOrderAction);
  }
  template<class Rows, class T, class Callback>
  void removeParked(Rows& rows, T& r, int id, Callback callback) {
    auto e = scope(r);
    if (e == Error::Ok) {
      const auto key = readField(parkedKey(r));
      auto it = std::find_if(rows.begin(), rows.end(), [&](const auto& row) {
        return readField(parkedKey(row)) == key;
      });
      if (it == rows.end()) e = Error::UnknownOrder;
      else rows.erase(it);
    }
    auto err = info(e);
    (spi->*callback)(&r, &err, id, true);
  }
  void handle(CThostFtdcRemoveParkedOrderField& r, int id) {
    removeParked(parkedOrders, r, id, &CThostFtdcTraderSpi::OnRspRemoveParkedOrder);
  }
  void handle(CThostFtdcRemoveParkedOrderActionField& r, int id) {
    removeParked(parkedActions, r, id, &CThostFtdcTraderSpi::OnRspRemoveParkedOrderAction);
  }
