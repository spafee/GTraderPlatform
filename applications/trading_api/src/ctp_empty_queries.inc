  // These collections are empty for this offline futures-only account.
  // If a producer is added, replace its empty reply with a real snapshot.
  REQUEST(QryExecOrder, QryExecOrder)
  REQUEST(QryQuote, QryQuote)
  REQUEST(QryForQuote, QryForQuote)
  REQUEST(QryOptionSelfClose, QryOptionSelfClose)
  REQUEST(QryCombAction, QryCombAction)
  REQUEST(QryOffsetSetting, QryOffsetSetting)
  REQUEST(QryEWarrantOffset, QryEWarrantOffset)
  REQUEST(QryInvestUnit, QryInvestUnit)
  REQUEST(QryCombLeg, QryCombLeg)
  REQUEST(QryTransferSerial, QryTransferSerial)
  REQUEST(QryAccountregister, QryAccountregister)
  REQUEST(QryContractBank, QryContractBank)
  REQUEST(QryTransferBank, QryTransferBank)

  template<class T> Error emptyScope(const T& r) const {
    if (!logged) return Error::NotLoggedIn;
    if constexpr (requires { r.InvestorID; }) {
      const auto e = scope(r);
      if (e != Error::Ok) return e;
    } else {
      // The bank directory and combination-leg requests have no owner fields.
      if constexpr (requires { r.BrokerID; })
        if (readField(r.BrokerID) != broker) return Error::WrongAccount;
      if constexpr (requires { r.AccountID; })
        if (readField(r.AccountID) != account) return Error::WrongAccount;
      if constexpr (requires { r.CurrencyID; })
        if (!matches(readField(r.CurrencyID), currency)) return Error::Unavailable;
    }
    if constexpr (requires { r.InsertTimeStart; })
      if (r.InsertTimeStart[0] || r.InsertTimeEnd[0]) return Error::Unavailable;
    return Error::Ok;
  }

  // An empty page is successful only after checking the caller and filters.
#define EMPTY_QUERY(name) \
  void handle(CThostFtdcQry##name##Field& r, int id) { \
    auto err = info(emptyScope(r)); \
    spi->OnRspQry##name(nullptr, &err, id, true); \
  }
  EMPTY_QUERY(ExecOrder)
  EMPTY_QUERY(Quote)
  EMPTY_QUERY(ForQuote)
  EMPTY_QUERY(OptionSelfClose)
  EMPTY_QUERY(CombAction)
  EMPTY_QUERY(OffsetSetting)
  EMPTY_QUERY(EWarrantOffset)
  EMPTY_QUERY(InvestUnit)
  EMPTY_QUERY(CombLeg)
  EMPTY_QUERY(TransferSerial)
  EMPTY_QUERY(Accountregister)
  EMPTY_QUERY(ContractBank)
  EMPTY_QUERY(TransferBank)
#undef EMPTY_QUERY
