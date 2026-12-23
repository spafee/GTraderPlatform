"""ADR 0032 executable specification. No storage or send authority."""
from dataclasses import dataclass, replace
import unittest


@dataclass(frozen=True)
class Head:
    partition: int
    writer: int
    generation: int
    manifest: int
    cut: int
    plan: int


@dataclass(frozen=True)
class Store:
    local: Head
    witness: Head
    # A bit per covered object is used only by the exhaustive reference.
    readable: tuple
    covered: bool = True
    online: bool = True


def full_oracle(s, request):
    return (s.online and s.covered and all(s.readable)
            and request == s.local == s.witness)


@dataclass(frozen=True)
class Authority:
    """Hypothetical independent service. A fault transition is synchronous."""
    head: Head
    target_cut: int
    revoked: bool = False
    consumed: bool = False

    def advance(self, previous, durable):
        # Only one ordinary Ready/Unknown pair, starting at an even cut.
        if (self.revoked or self.consumed or previous != self.head
                or durable.cut > self.target_cut or durable != replace(previous, cut=previous.cut + 1)):
            return replace(self, revoked=True)
        return replace(self, head=durable)

    def publish(self, local, request):
        # Model one indivisible transition including actual queue visibility.
        if (self.revoked or self.consumed or self.head.cut != self.target_cut
                or local != self.head or request != self.head):
            return self, False
        return replace(self, consumed=True), True


class IncrementalContract(unittest.TestCase):
    head = Head(1, 17, 8, 29, 300, 42)

    def test_crash_prefixes_and_uncertain_commit(self):
        initial = replace(self.head, cut=298)
        ready = replace(self.head, cut=299)
        unknown = self.head
        service = Authority(initial, unknown.cut)
        local = initial
        # Lose the caller after each durable step, including a lost commit ACK.
        for step in range(5):
            if step == 1:
                local = ready
            elif step == 2:
                service = service.advance(initial, local)
            elif step == 3:
                local = unknown
            elif step == 4:
                service = service.advance(ready, local)
            self.assertEqual(service.publish(local, unknown)[1], step == 4)
            # Restart fences the old session, including a committed Unknown.
            restarted = replace(service, revoked=True)
            self.assertFalse(restarted.publish(local, unknown)[1])
        self.assertTrue(Authority(initial, unknown.cut).advance(initial, unknown).revoked)
        self.assertTrue(service.advance(ready, unknown).revoked)

    def test_unread_fault_on_either_side_of_publication(self):
        for count in (1, 2, 17, 64):
            clean = Store(self.head, self.head, (True,) * count)
            for block in range(count):
                failed = replace(clean, readable=tuple(i != block for i in range(count)))
                for before in (True, False):
                    at_publish = failed if before else clean
                    service = Authority(self.head, self.head.cut, revoked=before)
                    service, visible = service.publish(self.head, self.head)
                    self.assertEqual(visible, full_oracle(at_publish, self.head))
                    service = replace(service, revoked=True)
                    self.assertFalse(service.publish(self.head, self.head)[1])

    def test_delayed_notification_counterexample(self):
        # Identical local input and last acknowledgement in two physical states.
        old = Authority(self.head, self.head.cut)
        healthy = Store(self.head, self.head, (True, True))
        broken = replace(healthy, readable=(False, True))
        self.assertTrue(old.publish(healthy.local, self.head)[1])
        self.assertTrue(old.publish(broken.local, self.head)[1])
        self.assertFalse(full_oracle(broken, self.head))

    def test_fencing_snapshot_rollback_and_replay(self):
        service = Authority(self.head, self.head.cut)
        for field, value in vars(self.head).items():
            stale = replace(self.head, **{field: value - 1})
            for local, request in ((stale, stale), (self.head, stale), (stale, self.head)):
                self.assertFalse(service.publish(local, request)[1], field)
        used, ok = service.publish(self.head, self.head)
        self.assertTrue(ok)
        self.assertFalse(used.publish(self.head, self.head)[1])

    def test_coverage_or_authority_loss_is_sticky(self):
        clean = Store(self.head, self.head, (True,))
        for failed in (replace(clean, covered=False), replace(clean, online=False)):
            self.assertFalse(full_oracle(failed, self.head))
            revoked = Authority(self.head, self.head.cut, revoked=True)
            self.assertFalse(revoked.publish(clean.local, self.head)[1])


if __name__ == "__main__":
    unittest.main()
