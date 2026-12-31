---
description: Merge dd-trace-dotnet changes from DataDog into the pyroscope-dotnet fork
allowed-tools: Bash(git *), Bash(cmake *), Bash(make *), Bash(gh *), Bash(gh pr create *), Bash(git add -A && git commit *), Read, Write, Edit, Glob, Grep
---

# Merge Datadog

Merge a specific tag from DataDog/dd-trace-dotnet into the fork.

Run the commands below as written, replacing the `<placeholders>`. If a command fails and
the step doesn't say what to do about it, stop and report the error.

## Choose the version and base

The user may provide the dd-trace-dotnet tag to merge (e.g. `v3.35.0`) and the base
branch. Always do steps 1-3. Use steps 4 and 5 for whatever the user didn't provide.

1. **Set up the remotes.** Check `git remote -v`, and add what is missing:
   ```
   git remote add upstream git@github.com:grafana/pyroscope-dotnet.git
   git remote add dd-trace-dotnet git@github.com:DataDog/dd-trace-dotnet.git
   ```
   An existing remote is fine if it points at the same repository in another form: cloud
   sessions rewrite GitHub URLs to https or a local proxy. If it points at a different
   repository, stop.

2. **Fetch.** Finding the version and merging both need the full history, so if
   `git rev-parse --is-shallow-repository` prints `true`, first run
   `git fetch upstream --unshallow`. Then:
   ```
   git fetch upstream
   git fetch dd-trace-dotnet --tags
   ```

3. **List the versions already merged to `main`, and the open merge PRs:**
   ```
   git log --oneline upstream/main | grep -iE "merge (tag|upstream|datadog)" | grep -oE "v[0-9]+\.[0-9]+\.[0-9]+" | sort -V | tail -5
   gh api --paginate "repos/grafana/pyroscope-dotnet/pulls?state=open&per_page=100" --jq '.[] | select(.head.repo.full_name == "grafana/pyroscope-dotnet") | select(.title | startswith("merge datadog v")) | [.title, .number, .head.ref, .base.ref] | @tsv' | sort -V
   ```
   Sorted by version, the open merge PRs must form one stack:
   - the lowest targets `main`, and each other one targets the branch of the one before it
   - each version is higher than the one below it, and the lowest is higher than the
     highest version on `main`

   Also, the highest one's branch must be named `dd_fork_update/<version>`. PRs stacked on
   any other branch (e.g. `kk/fork-update-*` from an older version of this skill) get no CI.

   If any of this is not the case, stop and report which PR is wrong.

4. **Base:** the branch of the highest open merge PR, as `upstream/<branch>`. If there are
   none, `upstream/main`.

5. **Version:** take the highest version from step 3, merged or open, and add one to its
   minor version. List that version's tags and pick the highest patch (e.g. `v3.35.1` over
   `v3.35.0`):
   ```
   git ls-remote --tags --refs dd-trace-dotnet 'refs/tags/v<major>.<next minor>.*'
   ```
   Ignore pre-release tags. If there are no tags, there is nothing to merge: stop.

Show the user the previous version, the new version and the base, and ask them to confirm
or change them. **In an autonomous session** (scheduled run, nobody to answer), go ahead
without asking.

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
  `upstream/main` into its branch and push. Changing the base alone does not start CI, so
  also do the merge and push if the base is already `main`: GitHub changes it by itself
  when the merged branch is deleted. Don't merge the PR before the new CI run passes.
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
- `tracer/` — we don't use the Datadog tracer at all. The one exception is
  `tracer/build/_build/version.props`: it holds the SDK version that the profiler build reads
  (CMake, MSBuild and `dd_version.h`), so we keep upstream's file and its version bump arrives
  with every merge. Never edit it by hand and never delete it.
- `profiler/src/Demos/`, `profiler/src/Tools/` — upstream demo code we don't need
- C# tests in `profiler/test/` — we keep only the C++ unit tests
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
  `--amend` and `git push --force` on the `dd_fork_update/<version>` branch being
  created, and only until its PR is open.
- Only push to `dd_fork_update/*` branches (or the existing branch of an open merge PR,
  when updating the stack) — never to `main`.

## Steps

1. **Prepare the merge**

   `<ref>` is usually the tag (`v3.38.0`), but can be a commit hash or a remote ref
   (`dd-trace-dotnet/main`). `<version>` is `<ref>` without the leading `v`, and with `/`
   replaced by `-`. `<base>` is the base chosen above.

   a. Check that the working tree is clean (`git status --porcelain` prints nothing) and
      that the ref exists:
      ```
      git rev-parse --verify "<ref>^{commit}"
      ```

   b. **Check that no open PR uses the branch name.** This merge replaces that branch,
      which would overwrite its PR and break every PR stacked on it.
      ```
      gh api --paginate "repos/grafana/pyroscope-dotnet/pulls?state=open&per_page=100" --jq '.[] | select(.head.ref == "dd_fork_update/<version>" or .base.ref == "dd_fork_update/<version>") | .html_url'
      ```
      Continue only if this succeeds and prints nothing. Never skip this check.

   c. Create the branch. This also resets a local branch left over from an earlier attempt.
      Leave a leftover remote branch alone: step 8 replaces it.
      ```
      git checkout --no-track -B dd_fork_update/<version> <base>
      ```

   d. Start the merge. It exits with an error because of conflicts, which is expected:
      ```
      git merge <ref> --no-commit --no-ff
      ```

   e. Remove what the fork doesn't carry:
      ```
      git rm -rfq --ignore-unmatch -- tracer ':(exclude)tracer/build/_build/version.props' profiler/src/Demos profiler/src/Tools shared/src/Datadog.Trace.ClrProfiler.Native shared/test .azure-pipelines .gitlab .gitlab-ci.yml docs profiler/docs
      git rm -rfq --ignore-unmatch profiler/test/Datadog.Profiler.IntegrationTests profiler/test/RuntimeMetrics.Tests profiler/test/Directory.Build.props
      git rm -rfq --ignore-unmatch build/cmake/FindSpdlog.cmake build/cmake/FindManagedLoader.cmake shared/src/native-lib/spdlog
      ```

      The `:(exclude)` keeps upstream's `tracer/build/_build/version.props`, the only file the
      fork carries from `tracer/`. Step f checks it.

   f. Keep our deletions, where we deleted a file and upstream changed it. This never removes
      `tracer/build/_build/version.props`, which is a `DU` conflict when `<base>` doesn't have it yet:
      ```
      git status --porcelain | grep '^DU ' | cut -c4- | grep -vx 'tracer/build/_build/version.props' | git rm -fq --pathspec-from-file=-
      ```
      Here and in the next step, `No pathspec was given` means there is nothing to remove.

      Then make sure the version file exists and holds the version being merged:
      ```
      grep -o '<DD_VersionPrefix>[^<]*' tracer/build/_build/version.props
      ```
      It must print `<DD_VersionPrefix><version>`. If the file is missing or conflicted, or shows
      an older version, take upstream's file:
      `git checkout <ref> -- tracer/build/_build/version.props`, then run the check again.

   g. Remove files that upstream added under `.github` and `.claude`:
      ```
      git diff --cached --name-only --diff-filter=A -- .github .claude | git rm -fq --pathspec-from-file=-
      ```

   h. If `.github/CODEOWNERS` exists, keep our version:
      ```
      git checkout --ours .github/CODEOWNERS
      git add .github/CODEOWNERS
      ```

   i. Update the submodules:
      ```
      git submodule update --init --recursive --jobs 6
      ```

2. **Resolve conflicts in CMake files first**
   - List all conflicted files: `git diff --name-only --diff-filter=U`
   - Resolve CMake-related conflicts first (`CMakeLists.txt`, `*.cmake` files)
   - Then verify cmake configures successfully:
     ```
     cmake -G "Unix Makefiles" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -S . -B _merge_datadog_build
     ```
     If downloading GoogleTest fails with a 403, the session's proxy doesn't allow GitHub
     archives. Clone it with git instead, outside the repo, at the commit named in
     `build/cmake/FindGoogleTest.cmake`:
     ```
     git clone https://github.com/google/googletest <dir>
     git -C <dir> checkout <commit>
     ```
     Then run the cmake command again with `-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=<dir>`.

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

6. **Review**, if the user asked for one before the PR is opened.

7. **Write the PR description**

    Find what changed in the profiler. Compare with `<base>`, which is not `main` for a
    stacked PR:
    ```
    git diff <base>...HEAD -- profiler shared build
    git log --no-merges --format='%h %H %s' <base>..<ref> -- profiler
    ```

    Write the description to a file outside the repo, in this format:

    ```markdown
    Merge dd-trace-dotnet <tag> into the fork.

    Stacked on #<parent PR>. Merge in order, with a merge commit, not squash.

    ## Summary

    <2-5 sentence high-level summary of what changed in the profiler, based on
    the diff and commit messages. Focus on functional changes, not mechanical
    merge details.>

    ## Upstream profiler commits

    | Commit | Message |
    |--------|---------|
    | [<short-sha>](https://github.com/DataDog/dd-trace-dotnet/commit/<full-sha>) | <first line of commit message> |

    ## Conflict resolutions

    <Each important conflict: file, how it was resolved and why.>
    ```

    - Leave out the "Stacked on" line if the PR targets `main`.
    - If there are no profiler commits, write "No profiler-specific commits in this
      release." instead of the table.
    - If there were no important conflicts, write "No significant conflicts."
    - If the user asked for more sections (e.g. review notes), add them at the end.

8. **Push and create a draft PR**

    `<base-branch>` is `<base>` without the `upstream/` prefix. Use the REST API:
    `gh pr` commands need GraphQL, which is not available in Claude Code cloud sessions.
    ```
    git push -u origin dd_fork_update/<version>
    ```
    If the push is rejected because the remote branch is left over from an earlier attempt,
    repeat the check in step 1b, then push with `--force`.
    ```
    gh api repos/grafana/pyroscope-dotnet/pulls -F draft=true -f base=<base-branch> -f head=dd_fork_update/<version> -f title="merge datadog <tag>" -F body=@<file> --jq '.number, .html_url'
    gh api repos/grafana/pyroscope-dotnet/issues/<number>/labels -f "labels[]=datadog-merge"
    ```

9. **Report back** with the PR URL and the description.

## Updating a PR description

If the PR changes after it is opened, update its description to match. Read the current
one first, and keep the sections that are still correct:
```
gh api repos/grafana/pyroscope-dotnet/pulls/<number> --jq .body
gh api -X PATCH repos/grafana/pyroscope-dotnet/pulls/<number> -F body=@<file> --jq .html_url
```
