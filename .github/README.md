# GitHub automation

## Athena synchronization

`workflows/sync-athena.yml` uses `hahihula/sync-athena@v2`, following
the workflow in `espressif/esp-usb`. It replaces the previous Jira issue,
comment, and scheduled PR synchronization workflows. The target Athena project
is **ESP IoT Solution**: issues are created under **GitHub Issues**, and PRs
are created as independent tasks under **Github PRs**.

Create a GitHub Environment named `athena-sync` and configure the following
GitHub Actions variables and secrets there, or at repository level.

| Variable | Required | Purpose |
| --- | --- | --- |
| `ATHENA_TICKET_PREFIX` | Yes | Team ticket prefix; issue #123 becomes `<PREFIX>-123`. |
| `ATHENA_ISSUES_FOLDER` | Yes | Existing project child for issues: `## GitHub Issues`. |
| `ATHENA_PRS_FOLDER` | Yes | Existing project child for PRs: `## Github PRs` (exact capitalization). |
| `ATHENA_PROJECT_UUID` | Yes | UUID of the `ESP IoT Solution` project. |
| `ATHENA_DB_PATH` | Yes | Athena database path for that project. |
| `ATHENA_BASE_URL` | Yes | Athena API server URL. |
| `SYNC_ATHENA_REGISTRY_USERNAME` | Yes | Username for the sync Action's internal Docker registry. |
| `ATHENA_EDITORS` | No | Comma-separated editor email addresses for synchronized tasks. |
| `ATHENA_CO_AUTHORS` | No | Comma-separated co-author email addresses for synchronized tasks. |

| Secret | Purpose |
| --- | --- |
| `ATHENA_TOKEN` | Athena bot token for the target project, with `nodes:read,nodes:write` scopes. |
| `SYNC_ATHENA_REGISTRY_TOKEN` | Registry credential with `read_registry` access to `idf/sync-athena`. |

The Action uses the workflow's GitHub token automatically. Its runner must
be able to reach both Athena and `gitlab.espressif.cn:5050` to pull the sync
image. The workflow uses `ubuntu-latest`, as in `esp-usb`; verify connectivity
when enabling it for this repository.

The workflow handles:

- Issue creation, editing, closing, and reopening.
- New and edited issue/PR conversation comments, under each item's own task.
- PR creation, editing, closing, reopening, and readiness for review. Each PR
  has its own task, even when it does not reference an issue. A merged PR is
  marked `DONE`; a PR closed without merging is marked `CANCELLED`.
- Manual issue backfill through **Actions > Sync to Athena > Run workflow**.
  Supply one issue number or a comma-separated list in `issue-numbers`, or a
  single PR number in `pr-number`. Both inputs may be used in the same run.
- Adding any label to an existing Issue or PR checks for its own numbered
  Athena task. A missing task is created under the corresponding parent;
  an existing task is left unchanged. A failed lookup stops the job instead
  of treating the task as missing. To retry with the same label, remove it
  and add it again. Historical comments are not backfilled.

The shared Action's `pr_to_comment` mode only links a PR under a related issue.
To create independent PR tasks, this workflow adapts the PR event to the
Action's `issue_to_task` input format, retaining the PR's number, title, body,
and state. GitHub issues and PRs share a number space, so their task keys do
not collide. Comments resolve using the item's own number and parent instead
of following issue references in a PR title. The shared Action uses issue-style
hashtag and comment wording for both kinds of task.

The parent variables refer to direct children of the project root. Existing
nodes are matched by their exact names; a missing name causes the shared
Action to create a new folder. Check spelling before enabling synchronization.
Athena renders the heading markers in these checklist names, so the UI shows
`GitHub Issues` and `Github PRs` while their stored names include the `## `
prefix. Use the stored names in the variables to reuse the existing nodes.

The PR job uses `pull_request_target` so fork PR events can access the base
repository's credentials. Label checks sparsely check out `.github/scripts`
at `github.workflow_sha`, the commit containing the workflow. PR head code is
never checked out or executed.
During rollout, verify the task and child nodes in Athena as well as the
workflow logs: some Athena API failures are reported as warnings without
failing the workflow.

`workflows/pr_approved.yml` remains responsible for syncing approved PRs to
GitLab. Its upstream `espressif/sync-pr-to-gitlab@v1` Action still requires
the legacy `JIRA_PROJECT` secret to parse PR titles; keep that secret until
the upstream Action is migrated. This is separate from Jira ticket syncing.
