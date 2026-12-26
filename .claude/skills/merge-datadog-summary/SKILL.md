---
description: Summarize a datadog merge PR with diff overview and profiler-related commit log
allowed-tools: Bash(gh *), Bash(git *), Read, Write, Glob, Grep
---

# Merge Datadog Summary

Generate a summary for a PR created by the `merge-datadog` skill and update
the PR description.

If the conversation already contains PR information (number, URL, branch name),
use that directly — do NOT list PRs to re-discover it.

Use the REST API (`gh api`), not `gh pr`: those commands need GraphQL, which is not
available in Claude Code cloud sessions.

Only as a last resort, if no PR info is available in context, list the open merge PRs
and take the one with the highest version:
```
gh api --paginate "repos/grafana/pyroscope-dotnet/pulls?state=open&per_page=100" --jq '.[] | select(.title | startswith("merge datadog v")) | [.number, .title, .base.ref, .head.ref] | @tsv'
```

## Steps

1. **Identify the PR and the DataDog tag**
   - Get PR metadata: `gh api repos/grafana/pyroscope-dotnet/pulls/<pr> --jq '{number, title, body, base: .base.ref, head: .head.ref, url: .html_url}'`
   - Extract the tag from the PR title (e.g. `merge datadog v3.35.0` → `v3.35.0`)

2. **Get the PR diff and find profiler-related changes**

   Compare with the PR's own base branch, which is not `main` for a stacked PR. Use
   local git, because the API truncates large PRs:
   ```
   git fetch upstream <base> <head>
   git diff upstream/<base>...upstream/<head> -- profiler shared build
   git log --no-merges --format='%h %H %s' upstream/<base>..<tag> -- profiler
   ```
   For each profiler-related commit, build the DataDog GitHub URL:
   `https://github.com/DataDog/dd-trace-dotnet/commit/<full-sha>`

3. **Write the summary**

   Compose a PR description in this format:

   ```markdown
   Merge dd-trace-dotnet <tag> into the fork.

   ## Summary

   <2-5 sentence high-level summary of what changed in the profiler, based on
   the diff and commit messages. Focus on functional changes, not mechanical
   merge details.>

   ## Upstream profiler commits

   | Commit | Message |
   |--------|---------|
   | [<short-sha>](https://github.com/DataDog/dd-trace-dotnet/commit/<full-sha>) | <first line of commit message> |
   | ... | ... |

   If there are no profiler-related commits, write "No profiler-specific commits
   in this release." instead of the table.

   ## Conflict resolutions

   <Each important conflict: file, how it was resolved and why. "No significant
   conflicts." if there were none.>
   ```

   For a PR that doesn't target `main`, add this after the first line:
   `Stacked on #<parent PR>. Merge in order, with a merge commit, not squash.`

   If the user asked for more sections (e.g. review notes), add them after
   "Conflict resolutions". When updating an existing description, keep the sections
   you are not regenerating.

4. **Update the PR description**

   Write the summary to a file outside the repo, then:
   ```
   gh api -X PATCH repos/grafana/pyroscope-dotnet/pulls/<pr> -F body=@<file> --jq .html_url
   ```

5. **Report back** — show the user the generated summary and confirm the PR was
   updated. Include the PR URL.
