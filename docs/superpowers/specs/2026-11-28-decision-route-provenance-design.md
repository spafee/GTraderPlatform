# Offline decision-to-route evidence V1

## Intent

GQD1 now persists the quote and deterministic candidate before returning it.
GRO1 type 3 binds a simulated route to a current GRF1 cut, but accepts a
caller-supplied intent with no proof that GQD1 ever produced it. This slice
binds one Ready route to one durable GQD1 candidate record and checks that
record again before a simulated claim. It does not make Strategy, Risk, OMS,
GRO1 and GRF1 one atomic transaction.

## Evidence and ownership

The open `DurableQuoteDecisionV1` object issues an inspection receipt only
for a durable Candidate record. The receipt identifies the GQD1 path,
device/inode, one-based record index, frame checksum, original GRF1 cut and
candidate intent. A verifier requires the same open journal to recheck its
named file bytes, historical GRF1 cut, exact record and candidate fields.
The receipt is data, not a security token: any caller can construct it, but
cannot pass verification without a matching durable record under the local
non-adversarial file model. After restart, the caller reopens GQD1 and obtains
the same receipt from the recovered candidate; no historical trusted cut is
minted.
A receipt after explicit recovery of a complete frame previously subject to
an uncertain sync proves durability at the recovery sync point, not that the
original evaluation call returned a candidate.

GRO1 type 4 is an opt-in reference-and-decision-bound Ready frame. Fields
26–30 store GRF1 publication sequence, device, inode, byte length and prefix
CRC. Field 31 stores a stable 64-bit fingerprint over the GQD1 receipt,
including path, file identity, record index, frame checksum and complete
intent. The type 4 frame retains the existing fixed length, CRC and commit
marker. Type 1/2/3 remain readable with unchanged semantics. A fingerprint
is an accidental mismatch guard, not a cryptographic authentication tag.
The recovered Entry stores its explicit frame type; type 3 field 31 remains
the GRF1 path hash, while type 4 field 31 is the decision fingerprint. The
fingerprint is FNV-1a 64 over the unsigned 64-bit big-endian length of the
native `path.string()` byte sequence and its exact bytes, followed by unsigned
64-bit big-endian device, inode, one-based record index, frame
CRC, then the ten `ExecutionIntentV1` fields in declaration order (signed
price reinterpreted as its 64-bit two's-complement bits). The caller must use
the same lexical path spelling after restart; no canonicalization is implied.

`enqueue_decision_bound` requires a current trusted GRF1 cut, a matching GQD1
receipt and the exact routed intent (the only permitted difference from the
candidate is a Risk-issued admission token). It verifies the receipt before
Risk route planning and again before the Ready append. The existing Risk/OMS
and source checks still apply. `claim_decision_bound` requires the same
current GRF1 cut and receipt, rechecks the GQD1 candidate and the bound
Risk/OMS/source state, then fsyncs HandoffUnknown before returning the plan.
The old claim methods cannot claim type 4. A mismatch leaves Ready unchanged.
An exact replay uses the same receipt fingerprint; a changed receipt for the
same plan is a conflict.

The admission token must already have been issued by Risk. This slice cannot
prove Risk admitted *because of* the GQD1 candidate, roll back a durable Risk
binding after a later GRF1/GQD1 failure, or prevent publication immediately
after the check. The no-send simulator boundary remains in force.

## Acceptance

1. Candidate receipt exists only for a durable Candidate, survives restart,
   and rejects changed GQD1 bytes, inode, reference cut or record index.
2. Type 4 Ready persists and claims with exact receipt after restart. Legacy
   claim/type 3 claim refuse type 4. Mismatched candidate intent, admission
   token, receipt or cut leaves Ready unchanged; exact replay works.
3. Type 1/2/3 recovery remains compatible. Type 4 frame CRC or structural
   damage fails recovery; a torn type 4 tail follows the existing GRO1
   torn-tail behavior. A type 4 receipt fingerprint changed with a recomputed
   frame CRC cannot be checked at GRO1 recovery, but must fail at claim when
   the supplied GQD1 receipt is verified. GQD1 file replacement or GRF1
   revision change blocks claim.
4. Run local Debug/Release CTest, exact-head four-matrix CI, review, merge
   and post-merge CI separately.
