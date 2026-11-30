#!/usr/bin/env bash
exec ssh -p 2222 -i ~/.ssh/id_ed25519_axon -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null axon@127.0.0.1 "$@"
