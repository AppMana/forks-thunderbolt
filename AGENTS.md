# AGENTS.md — AppMana Thunderbolt Stack (`forks-thunderbolt`)

## Repository Layout & Active Branch

- **Remote:** `https://github.com/AppMana/forks-thunderbolt.git`
- **Active fleet branch (Ubuntu 24.04 HWE 6.17 & 7.0 kernels):** `pub/tbfix-v7.0`
  (canonical local checkout at `~/Documents/forks-thunderbolt`).
- **Packages built from this tree (lockstep-versioned):**
  - `thunderbolt-tbfix-dkms` (`dkms/dkms.conf`): patched `thunderbolt.ko`, `thunderbolt_net.ko`, `rdma_rxe.ko`, and `/usr/bin/tb-loopback` (configurable same-host loopback rig toggle; off by default).
  - `thunderbolt-frame-dkms` (`dkms/frame/dkms.conf`): `thunderbolt_frame.ko` + `thunderbolt_frame_rxe.ko` (`Depends: thunderbolt-tbfix-dkms (= <version>)`).
  - `usb4-rdma-provider` (`drivers/thunderbolt_frame/packaging/version`): `libtbrxe` userspace verbs provider + udev rail helpers.
  - `thunderbolt-frame-tools`: `tbv-hang-repro` diagnostic harness.

Enable local git hooks once per clone/worktree so commits verify lockstep versions and warn if driver changes forgot a version bump:

```bash
./scripts/install-git-hooks.sh
```

## Testing Before Releasing (RED-to-GREEN Required)

1. **KUnit (`thunderbolt*`):**
   Sync `drivers/thunderbolt/` into the KUnit kernel tree (`~/Documents/linux-kunit-v7.0.12/drivers/thunderbolt`), write a failing KUnit test in `drivers/thunderbolt/test.c` modeling the real device behavior first (observe RED), then implement the fix and run:
   ```bash
   cd ~/Documents/linux-kunit-v7.0.12
   ./tools/testing/kunit/kunit.py run --build_dir=.kunit-tbv --arch=x86_64 'thunderbolt*'
   ```
2. **Version-tooling, loopback tooling, & DKMS header compile gate (Ubuntu HWE `6.17` & `7.0`):**
   ```bash
   ./tools/ci/test-version-tooling.sh
   ./tools/ci/test-tb-loopback.sh
   ./tools/ci/check-version-sync.sh
   ```

## How to Bump & Release a New Version (End-to-End Automated Pipeline)

**Never edit only one `dkms.conf` by hand.** `thunderbolt-tbfix-dkms` and `thunderbolt-frame-dkms` must share the exact same `PACKAGE_VERSION`.

1. **Bump the version in lockstep:**
   ```bash
   ./scripts/bump-version.sh <next-version>
   # Optional if userspace libtbrxe / udev rail helpers in drivers/thunderbolt_frame/packaging changed:
   # ./scripts/bump-version.sh <next-version> --provider <next-provider-version>
   ```
2. **Commit and push `pub/tbfix-v7.0`:**
   ```bash
   git add -A
   git commit -m "thunderbolt: <concise summary> (v<next-version>)"
   git push origin pub/tbfix-v7.0
   ```
3. **What happens automatically after pushing `pub/tbfix-v7.0`:**
   - **Flux + Tekton (`appmana-cluster-03`, namespace `appmana`):**
     `GitRepository/forks-thunderbolt-v70` (`appmana-cluster/src/clusters/appmana-cluster-03/appmana/thunderbolt/release-thunderbolt.yaml`) detects the new commit within 2 minutes and triggers `Pipeline/release-thunderbolt-stack` (`PipelineRun/release-thunderbolt-stack-<sha7>`).
   - **Automatic Git Tag & GitHub Release (`AppMana/forks-thunderbolt`):**
     Tekton verifies `dkms/dkms.conf` == `dkms/frame/dkms.conf`, pushes tag `v<next-version>` to `AppMana/forks-thunderbolt`, and `.github/workflows/release-artifacts.yml` builds all `.deb` packages, verifies clean DKMS compilation against both Ubuntu 24.04 HWE `6.17` and `7.0` kernel headers, and publishes non-draft GitHub Release `v<next-version>`.
   - **Automatic APT Repository Indexing (`AppMana/apt` -> `https://appmana.github.io/apt`):**
     Once all `.deb` release assets on `AppMana/forks-thunderbolt` `v<next-version>` report `uploaded`, the same Tekton `release-thunderbolt-stack` run updates `AppMana/apt` (`scripts/download-release-debs.sh` and `.github/workflows/publish-pages.yml`) to `v<next-version>` and pushes `main`, triggering `AppMana/apt`'s GPG-signed GitHub Pages publish workflow.
   - **Fleet Rollout via Ansible (`appmana-management`):**
     `playbook_worker.yaml` (`Stream 5` + `Stream 7`) queries `apt-cache madison` dynamically (no hardcoded version pins in Ansible) and stages the newest published `thunderbolt-tbfix-dkms` and `thunderbolt-frame-dkms` into DKMS + initramfs:
     ```bash
     cd ~/Documents/appmana/appmana-management/src/appmana_management
     ansible-playbook -i inventory.yaml playbook_worker.yaml --tags tbfix,thunderbolt_frame
     ```

## Inspecting Pipeline Progress

```bash
KUBECONFIG=~/.config/appmana/bootstrap/cluster03-kubeconfig.yaml \
  kubectl --context local -n appmana get gitrepository/forks-thunderbolt-v70 pipelineruns -l tekton.dev/pipeline=release-thunderbolt-stack
gh run list -R AppMana/forks-thunderbolt -L 5
gh run list -R AppMana/apt -L 5
```
