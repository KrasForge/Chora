# Lobby

A hall with two exits, two racks and a crate. In `blocked.json` the crate stands in front of the east
exit: 0.22 m are left of the 1.00 m that `scenario.json` asks for, and 20 people need 13.05 s instead of
12 s. In `moved.json` it stands 1 m further north and every check passes.

```sh
chora import-scene examples/lobby/blocked.json
chora simulate <scene> examples/lobby/scenario.json --key key.pem
```

`expected.sha256` has the digests of the six pictures, `expected-simulation.json` the last state hash and the
hash chain of both simulations. `deploy/smoke.sh IMAGE` compares them.
