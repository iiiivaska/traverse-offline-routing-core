# Fixture Provenance Registry (`offline-routing-core`)

Every coordinate-bearing fixture published in this SDK MUST be synthetically
generated inside an allowlisted test bounding box. All `.tar` tile pack archives
used by tests and `examples/demo-app/` are synthesized deterministically at runtime
in temporary directories (zero `.tar`/`.gz` binaries committed in Git).

| File | Origin | Synthetic Bounding Box | Personal Data |
| --- | --- | --- | --- |
| `synthetic_cross_border_request.json` | Procedural synthetic test waypoints (Berlin Tiergarten public park) | `lat: [52.500, 52.530], lon: [13.330, 13.390]` | None |
