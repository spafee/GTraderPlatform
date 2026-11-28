# Versioned Market Reference Contract V1

## Purpose

Issue #5 asks for shared Instrument, Currency, Calendar, TradingDay, Decimal,
and Book contracts. The existing simulated quote strategy accepts instrument
ticks and lots without a reference snapshot. This slice gives it one coherent,
immutable, in-process reference value before it can emit an intent. It is not
a security or financial authority for live orders.

## Contract and ownership

- `DecimalV1` is a signed base-10 coefficient plus scale in `[0, 9]`. A
  positive value is required for instrument price tick, lot size, and contract
  multiplier. This slice does not multiply prices, calculate notional, round,
  or convert currencies. No binary floating point is used.
- `CurrencyV1` identifies a quote currency by nonzero ID, revision, and an
  uppercase ASCII code of 3 to 12 letters/digits. `minor_units` is in `[0,9]`.
  The code is a local reference label, not an ISO registry assertion.
- `CalendarV1` has nonzero ID/revision and a lexical `zone_label` (1 to 64
  ASCII characters; slash-separated segments begin with a letter and contain
  only letters, digits, underscore, hyphen or plus). The label may carry an
  IANA name, but this contract does not check registry membership. No session,
  holiday, DST, or UTC timestamp to trading-day calculation is inferred.
- `TradingDayV1` binds calendar ID/revision to a valid Gregorian YYYYMMDD date,
  including leap-year checks. A normalized quote carries this value as an
  adapter assertion; this slice validates its structure and reference match,
  but does not independently prove the venue's trading date.
- `BookV1` binds tenant, account, book, and revision. It does not assume the
  book's reporting currency equals an instrument's quote currency. `InstrumentV1`
  binds venue/instrument, quote currency, calendar, revision, and positive
  decimal tick, lot unit, and multiplier. All IDs and revisions are nonzero.
- `MarketReferenceV1` contains one matching Currency, Calendar, Book and
  Instrument. A strategy evaluator holds a copy fixed for its lifetime. It
  rejects an invalid snapshot or a mismatch with configured tenant/account/
  book/venue/instrument before accepting quotes. Each new quote must carry a
  valid trading day matching the pinned calendar ID/revision. A duplicate
  quote still replays the first decision exactly; changing its trading day is
  a conflicting duplicate.
- The already versioned `ExecutionIntentV1` remains a logical tick/lot intent;
  no disk format, wire schema, external reference service, or catalog rollout
  is introduced. Other business modules remain independent. A later slice
  must define reference publication, revision cut and monetary conversion
  before any settlement amount can be trusted.

## Acceptance

1. Contract tests cover valid and invalid decimal, currency, calendar,
   Gregorian dates, instrument and book references, including cross-reference
   mismatch and zero versions.
2. Strategy and offline Risk route tests use the pinned reference and trading
   day. Invalid reference or quote trading day emits no candidate and fails
   closed. Existing sequence, replay, freshness, Risk, OMS and EMS checks pass.
3. Debug/Release local CMake/CTest, exact-head Linux/macOS CI, review, merge,
   and post-merge CI are recorded separately.

## Limits

This is a simulated single-reference catalog slice. It does not establish a
live Instrument Master, true trading calendar, financial amount, position
valuation, settlement, or production-safe market-data provenance.
