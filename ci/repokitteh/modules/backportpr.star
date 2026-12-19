# Labels a Pull request that targets a release branch, rather than `main`.
#
# use("github.com/envoyproxy/envoy/ci/repokitteh/modules/backportpr.star")
#

BACKPORT_PR_LABEL = "backport/pr"
RELEASE_BRANCH_PREFIX = "release/v"

# The release and dev PRs that the release automation raises are not backports.
RELEASE_AUTOMATION = "publish-envoy[bot]"

def _pr_data(repo_owner, repo_name, issue_number):
    return github.call(
        method = "GET",
        path = "repos/%s/%s/pulls/%s" % (repo_owner, repo_name, issue_number),
    )["json"]

def _is_backport(pr):
    return (
        pr["base"]["ref"].startswith(RELEASE_BRANCH_PREFIX) and
        pr["user"]["login"] != RELEASE_AUTOMATION
    )

def _pr(action, issue_number, repo_owner, repo_name):
    # `edited` is included as the base branch of a PR can be changed after it is opened.
    if action not in ["opened", "reopened", "edited"]:
        return
    pr = _pr_data(repo_owner, repo_name, issue_number)
    labelled = BACKPORT_PR_LABEL in [label["name"] for label in pr["labels"]]
    if _is_backport(pr):
        if not labelled:
            github.issue_label(BACKPORT_PR_LABEL)
    elif labelled and action == "edited":
        github.issue_unlabel(BACKPORT_PR_LABEL)

handlers.pull_request(func = _pr)
