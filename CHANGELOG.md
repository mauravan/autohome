# Changelog

## 2027-01-01

### Fixed — 1.54" normal page never replaced the setup QR

Ported from `main` (`082abd845e`). The e-paper refresh aborted (`Display update took ~130 ms`,
BUSY falls ~12 ms after the refresh command) whenever `vbat_gate` (GPIO20) was low: the
firmware turned the gate off right after the battery sample, so the normal-page render ran
with GPIO20 low and the glass kept the setup QR. The gate is now turned off only at sleep
entry (before `deep_sleep.enter`).

- `co2-node-base.yaml`: `finish_wake` keeps `vbat_gate` on through `transport_quiesce` and the
  normal-page render; `switch.turn_off: vbat_gate` moved directly before `deep_sleep.enter`.
- `co2-node-setup.yaml`: DEBUG boot-state log
  (`setup: boot: provisioned=… setup_mode=… cold_boot=… skip_window=…`).
- `README.md`: GPIO20 gate constraint, stuck-QR troubleshooting entry, gate-off-at-sleep note.

Panel deep-sleep on this branch remains mode 2 (`0x10 0x03`): every refresh rewrites the full
window, so retained RAM is not used.
