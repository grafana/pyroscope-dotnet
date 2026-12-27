---
description: Merge dd-trace-dotnet changes from DataDog into the pyroscope-dotnet fork
allowed-tools: Bash(git *), Bash(cmake *), Bash(make *), Bash(gh *), Bash(gh pr create *), Bash(git add -A && git commit *), Bash(*/.claude/skills/merge-datadog/*.sh), Read, Write, Edit, Glob, Grep
---

# Merge Datadog

Merge a specific tag from DataDog/dd-trace-dotnet into the fork.

The user may provide the dd-trace-dotnet tag to merge (e.g. `v3.35.0`) and the base
branch. Work out the defaults with:

```
.claude/skills/merge-datadog/plan-next-merge.sh
```

It prints the open merge PRs and:
- `PREVIOUS`: the highest version merged to `main` or in an open merge PR
- `NEXT`: the next minor version, at its highest patch. Empty means there is nothing to
  merge: stop.
- `BASE`: the branch to build on. This is the branch of the topmost open merge PR, or
  `upstream/main` if there are none.

If the script fails, stop and report its error.

Show the user `PREVIOUS`, `NEXT` and `BASE`, and ask them to confirm or change the version
and base. **In an autonomous session** (scheduled run, nobody to answer), use `NEXT` and
`BASE` without asking.

## Stacked PRs

Merge PRs can be stacked, so a new version doesn't have to wait for the previous PR to be
reviewed. The lowest version targets `main`; each following PR targets the branch of the
previous one.

- Branches must be named `dd_fork_update/<version>`, even if the session suggests another
  branch name: CI runs only for PRs that target `main` or `dd_fork_update/**`.
- PR titles must be exactly `merge datadog <tag>`: this is how the stack is found.
- Merge the stack from the bottom up, with merge commits, never squash.
- When the bottom PR is merged, set the base of the next one to `main`
  (`gh api -X PATCH repos/grafana/pyroscope-dotnet/pulls/<n> -f base=main`), then merge
  `upstream/main` into its branch and push. Changing the base alone does not start CI.
- When a branch in the stack gets new commits, merge it into the branch above it, and so
  on up the stack. Never rebase.

## Fork context

| Remote     | Repository                          |
|------------|-------------------------------------|
| `dd-trace-dotnet` | git@github.com:DataDog/dd-trace-dotnet.git  |
| `upstream` | git@github.com:grafana/pyroscope-dotnet.git |

DataDog/dd-trace-dotnet contains both a **tracer** and a **profiler**.
Our fork only uses the **profiler** — the tracer is completely removed.

What we strip from DataDog on every merge:
- `tracer/` — we don't use the Datadog tracer at all
- `profiler/src/Demos/`, `profiler/test/`, `profiler/src/Tools/` — upstream demo/test code we don't need
- `shared/test/` — upstream shared test code
- `.azure-pipelines/`, `.gitlab/` — upstream CI configs; we use GitHub Actions only
- `.github/` additions from upstream — we keep only our own pyroscope-specific workflows
- `.claude/` additions from upstream — we keep only our own claude configuration
- `.gitlab-ci.yml` — upstream CI config; we use GitHub Actions only
- `docs/`, `profiler/docs/` — upstream documentation
- `shared/src/Datadog.Trace.ClrProfiler.Native` — not used in our fork
- `build/cmake/FindSpdlog.cmake`, `shared/src/native-lib/spdlog`, `build/cmake/FindManagedLoader.cmake` — we use git submodules for these instead

When resolving conflicts, keep this context in mind: if a conflict involves code paths
related to the tracer, Azure CI, upstream demos, or upstream .github workflows, our side
(deletion/absence) is correct.

**IMPORTANT — git safety rules:**
- Never create PRs or push to the DataDog repo. All PRs must be opened in
  `grafana/pyroscope-dotnet`, targeting `main` or the `dd_fork_update/*` branch below.
- Never rebase or rewrite history. The only allowed destructive operations are
  `--amend` and `--force-push` on the merge commit created in step 5, and only until
  its PR is open.
- Only push to `dd_fork_update/*` branches (or the existing branch of an open merge PR,
  when updating the stack) — never to `main`.

The scripts below should be executed as is, as executable, without passing it to the bash.  `.claude/skills/merge-datadog/find-previously-merged-version.sh` instead of `bash .claude/skills/merge-datadog/find-previously-merged-version.sh`

## Steps

1. **Run the prepare-merge script (steps 1-9)**
   ```
   .claude/skills/merge-datadog/prepare-merge.sh <ref> <base>
   ```
   `<ref>` can be a tag (`v3.38.0`), a commit hash, or a remote ref (`dd-trace-dotnet/main`).
   `<base>` is the branch to build on: `BASE` from above, or the user's choice.

   This single script handles everything up through step 9:
   - Adds `dd-trace-dotnet` remote (if missing) and fetches
   - Verifies `<ref>` resolves to a commit (aborts if not)
   - Aborts if an open PR uses the branch `dd_fork_update/<version>`
   - Creates that branch from `<base>` (re-creates if it already exists)
   - Starts the merge (`--no-commit --no-ff`)
   - Removes directories not carried in the fork (tracer, demos, tests, CI configs, docs, etc.)
   - Removes files replaced by git submodules (spdlog, ManagedLoader, etc.)
   - Resolves DU conflicts (deleted-by-us / updated-by-upstream)
   - Removes upstream `.github` and `.claude` additions
   - Resolves `.github/CODEOWNERS` to the fork version

   At the end the script prints the list of remaining conflicts, if any.

2. **Resolve conflicts in CMake files first**
   - List all conflicted files: `git diff --name-only --diff-filter=U`
   - Resolve CMake-related conflicts first (`CMakeLists.txt`, `*.cmake` files)
   - Then verify cmake configures successfully:
     ```
     export no_proxy="${no_proxy:+$no_proxy,}github.com,codeload.github.com,githubusercontent.com,objects.githubusercontent.com,release-assets.githubusercontent.com"
     export NO_PROXY="$no_proxy"
     CXX=clang++ CC=clang cmake -G "Unix Makefiles" -S . -B _merge_datadog_build
     ```
     Run all three lines in one command. The `no_proxy` lines are for Claude Code cloud
     sessions, whose GitHub proxy returns 403 for archives that CMake's FetchContent
     downloads (e.g. GoogleTest). They need an environment that allows direct network
     access, and are not needed elsewhere.

     Fix any cmake errors before proceeding to other conflicts.

3. **Resolve remaining conflicts**
   - For version conflicts in binary/DLL/package references (e.g. NuGet versions,
     library versions, dependency pinning), always pick the **higher version**
   - Prefer our fork's changes for pyroscope-specific code
   - Ask the user when unsure which side to keep. In an autonomous session, keep the
     fork's behaviour
   - Note every important conflict, how it was resolved and why: the PR description needs it

4. **Verify the build** (only the targets we use)

    **Note:** The build may take significant time (several minutes). Use a generous timeout
    (e.g. 600000ms).

    ```
    cmake --build _merge_datadog_build --target Pyroscope.Profiler.Native Datadog.Linux.ApiWrapper.x64 -j"$(nproc)"
    ```

    Report any build errors and fix them before committing.

5. **Commit the merge**
    - `git add -A && git commit` with message: `merge datadog <tag>`

6. **Push and create a draft PR**

    If the user asked for a review before the PR is opened, do it now.

    `<base-branch>` is `<base>` without the `upstream/` prefix. Use the REST API:
    `gh pr` commands need GraphQL, which is not available in Claude Code cloud sessions.
    ```
    git push -u origin dd_fork_update/<version>
    gh api repos/grafana/pyroscope-dotnet/pulls -F draft=true -f base=<base-branch> -f head=dd_fork_update/<version> -f title="merge datadog <tag>" -f body="Merge dd-trace-dotnet <tag> into the fork." --jq '.number, .html_url'
    gh api repos/grafana/pyroscope-dotnet/issues/<number>/labels -f "labels[]=datadog-merge"
    ```

7. **Generate PR summary**
    After the PR is created, invoke the `merge-datadog-summary` skill to generate
    a detailed summary and update the PR description.
