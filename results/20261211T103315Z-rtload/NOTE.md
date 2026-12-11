# Note on this run (written afterwards)

Driver a3b696f (after the D1/D2 fixes), image built from this branch, backend vhost-device-can
with patches 0001-0005 (eea81e6). This is the only rt-load run of 2026-12-11 that was taken with
no other workload on the host: the Phoenix stepkill sweep (a separate project on the same host)
had exited before it started (checked twice, 60 s apart) and had not restarted when it ended.
Load average at start 0.36.

Runs NOT used (kept outside the repo, in ~/vc-build/logs/rtload-overlap-1211/ on the build
host): 20261211T093004Z (during a stepkill sweep, load average about 5), 20261211T103402Z
(a stepkill sweep started before it ended) and 20261211T103442Z (during a stepkill sweep).
