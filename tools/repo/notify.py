# Script for collecting PRs in need of review, and informing maintainers via
# slack.
#
# The tool can be used in `--dry_run` mode or `--report` mode. In the latter
# case it will just dump a report, and in the former it will show what it would
# post to slack
#
# NOTE: Slack IDs can be found in the user's full profile from within Slack.

import datetime
import html
import json
import os
import pathlib
import re
import sys
from datetime import datetime as dt
from functools import cached_property

import aiohttp
import yaml

from slack_sdk.web.async_client import AsyncWebClient
from slack_sdk.errors import SlackApiError

from aio.api import github as github
from aio.core.functional import async_property
from aio.run import runner

ENVOY_REPO = "envoyproxy/envoy"
# The most days an override may be for, as `oncall` has it.
LONGEST_OVERRIDE = 366


def _day(day):
    """A day of the rotation, which YAML reads as a date unless it is quoted."""
    return day if isinstance(day, datetime.date) else datetime.date.fromisoformat(str(day))


def oncall_on(rotation, day):
    """Who is on-call on a day, from the rotation (`tools/oncall/rotation.yaml`): whoever has
    an override of it, the first if they overlap, or else whose week it is, as they are a week
    each from `start_date`, in turn. Nobody before it starts, or before the week it was last
    changed in, as who was then is not kept. As `oncall who`, in the toolshed's `rust/ci-site`."""
    start = _day(rotation["start_date"])
    since = start
    if rotation.get("updated"):
        since = max(start, start + datetime.timedelta(days=(_day(rotation["updated"]) - start).days // 7 * 7))
    if day < since:
        return None
    for override in rotation.get("overrides") or []:
        first = _day(override["start_date"])
        if first <= day < first + datetime.timedelta(days=override["duration_days"]):
            return override["oncall"]
    return rotation["rotation"][(day - start).days // 7 % len(rotation["rotation"])]


def rotation_problems(rotation):
    """What is wrong with the rotation, which `oncall check` would say as well, and would not
    publish it for, so that it is not merged as it is."""
    problems = []
    try:
        _day(rotation.get("start_date"))
    except (TypeError, ValueError):
        problems.append(f"It starts from {rotation.get('start_date')!r}, which is not a day")
    logins = rotation.get("rotation") or []
    if not logins:
        problems.append("There is nobody in it")
    seen = set()
    for login in logins:
        if not isinstance(login, str) or not login.strip():
            problems.append(f"{login!r} in it is not a login")
        if str(login).lower() in seen:
            problems.append(f"{login} is in it more than once")
        seen.add(str(login).lower())
    days = []
    for override in rotation.get("overrides") or []:
        try:
            start = _day(override.get("start_date"))
        except (TypeError, ValueError):
            start = None
        # A whole number, as it is read, and not text which could be one.
        length = override.get("duration_days")
        length = length if type(length) is int else 0
        if not start or not 0 < length <= LONGEST_OVERRIDE:
            problems.append(
                f"The override of {override.get('oncall')} from {override.get('start_date')!r} "
                f"is not for 1 to {LONGEST_OVERRIDE} days from a day")
            continue
        days.append((start, start + datetime.timedelta(days=length), override.get("oncall")))
    days.sort(key=lambda override: override[0])
    for (_, end, oncall), (start, _, other) in zip(days, days[1:]):
        if start < end:
            problems.append(f"The overrides of {oncall} and of {other} overlap")
    return problems


# The sections of OWNERS.md of the maintainers, who are maintainers in reviewers.yaml, and in the
# on-call rotation, and of those who are maintainers only of /mobile, who are mobile maintainers
# in reviewers.yaml, and not in the rotation.
MAINTAINER_SECTIONS = ("Senior maintainers", "Maintainers")
MOBILE_SECTION = "Envoy mobile maintainers"


def owners_of(owners):
    """The GitHub logins of each section of OWNERS.md, by its title."""
    sections = {}
    title = None
    for line in owners.splitlines():
        if line.startswith("# "):
            title = line[2:].strip()
            sections.setdefault(title, [])
        elif title and (login := re.match(r"\* .*?\(\[([^\]]+)\]\(https://github\.com/", line)):
            sections[title].append(login.group(1))
    return sections


def owners_problems(owners, reviewers, rotation):
    """Where reviewers.yaml, or the on-call rotation, is not as OWNERS.md says: its maintainers
    are maintainers, and in the rotation, and those only of /mobile are mobile maintainers."""
    sections = owners_of(owners)
    problems = [
        f"OWNERS.md has no {title!r} section"
        for title in (*MAINTAINER_SECTIONS, MOBILE_SECTION) if not sections.get(title)]
    if problems:
        return problems
    maintainers = {
        login.lower(): login for title in MAINTAINER_SECTIONS for login in sections[title]}
    mobile = {
        login.lower(): login for login in sections[MOBILE_SECTION]
        if login.lower() not in maintainers}

    def marked(key):
        return {
            login.lower(): login
            for login, reviewer in reviewers.items() if (reviewer or {}).get(key)}

    rotating = {str(login).lower(): login for login in rotation.get("rotation") or []}
    for key, expected, said in (("maintainer", maintainers, "a maintainer"),
                                ("mobile-maintainer", mobile, "a mobile maintainer only")):
        found = marked(key)
        problems += [
            f"{login} is {said} in OWNERS.md, but not {key} in reviewers.yaml"
            for name, login in sorted(expected.items()) if name not in found]
        problems += [
            f"{login} is {key} in reviewers.yaml, but not {said} in OWNERS.md"
            for name, login in sorted(found.items()) if name not in expected]
    problems += [
        f"{login} is a maintainer in OWNERS.md, but not in the on-call rotation"
        for name, login in sorted(maintainers.items()) if name not in rotating]
    problems += [
        f"{login} is in the on-call rotation, but not a maintainer in OWNERS.md"
        for name, login in sorted(rotating.items()) if name not in maintainers]
    return problems


ISSUE_LINK = "https://github.com/envoyproxy/envoy/issues?q=is%3Aissue+is%3Aopen+label%3Atriage"
SLACK_EXPORT_URL = "https://api.slack.com/apps/A023NPQQ33K/oauth?"
CI_TRIAGE_LINK = "https://docs.google.com/document/d/1alWWsy6o_IR9iLAyIxtrrSK7Yoy_er3zHU1w98dPdII/edit#heading=h.e8mas09g7s19"


class RepoNotifier(runner.Runner):

    @cached_property
    def api_reviewers(self):
        """Only notify API reviewers who aren't maintainers.
        Maintainers are already notified of pending PRs."""
        return {k: v["slack"] for k, v in self.reviewers.items() if v.get("api")}

    @property
    def dry_run(self):
        return self.args.dry_run

    @cached_property
    def first_pass_reviewers(self):
        """First pass reviewers who are not maintainers should get
        notifications but not result in a PR not getting assigned a
        maintainer owner."""
        return {k: v["slack"] for k, v in self.reviewers.items() if v.get("first-pass")}

    @cached_property
    def github(self):
        return github.GithubAPI(self.session, "", oauth_token=self.github_token)

    @cached_property
    def github_token(self):
        return os.getenv('GITHUB_TOKEN')

    @async_property(cache=True)
    async def maintainer_notifications(self):
        return (await self.tracked_prs)["maintainer_notifications"]

    @cached_property
    def maintainers(self):
        # One without a Slack id is said to be by `rotation_problems`, rather than failing here.
        return {k: v.get("slack") for k, v in self.reviewers.items() if v.get("maintainer")}

    @cached_property
    def mobile_maintainers(self):
        """Mobile maintainers, by their Slack ids, if they have them: a pull request assigned to
        one has a maintainer, but only those with a Slack id are notified."""
        return {k: v.get("slack") for k, v in self.reviewers.items() if v.get("mobile-maintainer")}

    @cached_property
    def owners(self):
        return pathlib.Path(self.args.owners).read_text()

    @async_property
    async def pulls(self):
        async for pull in self.repo.getiter("pulls"):
            skip = (
                pull["draft"] or pull["user"]["login"] == "dependabot[bot]"
                or self.is_waiting(pull))
            if skip:
                self.log.notice(f"Skipping {pull['title']} {pull['url']}")
                continue
            yield pull

    @cached_property
    def repo(self):
        return self.github[ENVOY_REPO]

    @cached_property
    def reviewers(self):
        return yaml.safe_load(pathlib.Path(self.args.reviewers).read_text())

    @cached_property
    def session(self):
        return aiohttp.ClientSession()

    @async_property(cache=True)
    async def shepherd_notifications(self):
        return (await self.tracked_prs)["shepherd_notifications"]

    @property
    def should_report(self):
        return self.args.report

    @cached_property
    def slack_client(self):
        return AsyncWebClient(token=self.slack_bot_token)

    @cached_property
    def slack_bot_token(self):
        return os.getenv('SLACK_BOT_TOKEN')

    @cached_property
    def slo_max(self):
        """on Monday, allow for 24h + 48h."""
        hours = (72 if datetime.date.today().weekday() == 0 else 24)
        return datetime.timedelta(hours=hours)

    @async_property(cache=True)
    async def stalled_prs(self):
        return (await self.tracked_prs)["stalled_prs"]

    @cached_property
    def oncall(self):
        """The GitHub login of whoever is on-call today (UTC), if anybody is."""
        try:
            return oncall_on(self.rotation, datetime.datetime.now(datetime.timezone.utc).date())
        except (ArithmeticError, KeyError, LookupError, TypeError, ValueError) as e:
            self.log.error(f"Unable to find who is on-call in {self.args.rotation}: {e!r}")

    @cached_property
    def oncall_slack_handle(self):
        return self.reviewers.get(self.oncall, {}).get("slack")

    @cached_property
    def rotation(self):
        return yaml.safe_load(pathlib.Path(self.args.rotation).read_text())

    @cached_property
    def rotation_problems(self):
        """What is wrong with the on-call rotation, and those in it, or with an override of it,
        who cannot be notified."""
        oncalls = [*(self.rotation.get("rotation") or [])]
        oncalls += [override.get("oncall") for override in self.rotation.get("overrides") or []]
        return [
            *(f"{self.args.rotation}: {problem}" for problem in rotation_problems(self.rotation)),
            *owners_problems(self.owners, self.reviewers, self.rotation),
            *(
                f"{oncall} is on-call in {self.args.rotation}, but is not a maintainer with a Slack "
                f"id in {self.args.reviewers}" for oncall in dict.fromkeys(oncalls)
                if not self.maintainers.get(oncall))
        ]

    @async_property(cache=True)
    async def tracked_prs(self):
        # A dict of maintainer : outstanding_pr_string to be sent to slack
        # A placeholder for unassigned PRs, to be sent to #maintainers eventually
        maintainers_and_prs = dict(unassigned=[])
        # A dict of shepherd : outstanding_pr_string to be sent to slack
        api_review = {}
        # Out-SLO PRs to be sent to #envoy-maintainer-oncall
        stalled_prs = []

        # TODO: pre-filter these
        async for pull in self.pulls:
            updated_at = dt.fromisoformat(pull["updated_at"].replace('Z', '+00:00'))
            age = dt.now(datetime.timezone.utc) - dt.fromisoformat(
                pull["updated_at"].replace('Z', '+00:00'))
            message = self.pr_message(age, pull)

            if await self.needs_api_review(pull):
                for assignee in self.get_assignees(pull, self.api_reviewers):
                    api_review[assignee["login"]] = api_review.get(
                        assignee["login"],
                        [f"Hello, {assignee['login']}, here are your PR reminders for the day"])
                    api_review[assignee["login"]].append(message)

            # If the PR has been out-SLO for over a day, inform on-call
            if age > self.slo_max + datetime.timedelta(hours=36):
                stalled_prs.append(message)

            has_maintainer = False
            assignees = self.get_assignees(
                pull, {**self.maintainers, **self.mobile_maintainers, **self.first_pass_reviewers})
            for assignee in assignees:
                if assignee["login"] in {**self.maintainers, **self.mobile_maintainers}:
                    has_maintainer = True
                maintainers_and_prs[assignee["login"]] = maintainers_and_prs.get(
                    assignee["login"], [])
                maintainers_and_prs[assignee["login"]].append(message)

            # If there was no maintainer, track it as unassigned.
            if not has_maintainer and not self.is_contrib(pull):
                maintainers_and_prs['unassigned'].append(message)

        return dict(
            maintainer_notifications=maintainers_and_prs,
            shepherd_notifications=api_review,
            stalled_prs=stalled_prs)

    @async_property(cache=True)
    async def unassigned_prs(self):
        return (await self.maintainer_notifications)["unassigned"]

    def add_arguments(self, parser) -> None:
        super().add_arguments(parser)
        parser.add_argument('reviewers', help="YAML reviewer config")
        parser.add_argument('rotation', help="YAML on-call rotation")
        parser.add_argument(
            'owners', help="OWNERS.md, which reviewers.yaml and the rotation follow")
        parser.add_argument(
            '--dry_run',
            action="store_true",
            help="Dont post slack messages, just show what would be posted")
        parser.add_argument('--report', action="store_true", help="Print a report of current state")

    def get_assignees(self, pull, assignees):
        for assignee in pull["assignees"]:
            if assignee["login"] in assignees:
                yield assignee

    def is_contrib(self, pr):
        for label in pr["labels"]:
            if label["name"] == "contrib":
                return True
        return False

    def is_waiting(self, pr):
        for label in pr["labels"]:
            if label["name"].startswith("waiting"):
                return True
        return False

    async def needs_api_review(self, pull):
        """Returns true if the PR needs an LGTM from an API shepherd."""
        if "api" not in [label["name"] for label in pull["labels"]]:
            return False
        # repokitten tags each commit as pending unless there has been an API LGTM
        # since the latest API changes. If this PR is tagged pendding it needs an
        # API review, otherwise it's set.
        status = (await self.repo.getitem(f"commits/{pull['head']['sha']}/status"))
        return status["state"] == "pending" if status["total_count"] else False

    async def notify(self):
        await self.post_to_oncall()
        await self.post_to_assignees()

    async def post_to_assignees(self):
        review_notifications = ((self.api_reviewers, await self.shepherd_notifications),
                                (self.maintainers, await self.maintainer_notifications),
                                (self.mobile_maintainers, await self.maintainer_notifications),
                                (self.first_pass_reviewers, await self.maintainer_notifications))
        for assignees, messages in review_notifications:
            await self._post_to_assignees(assignees, messages)

    async def post_to_oncall(self):
        try:
            unassigned = "\n".join(await self.unassigned_prs)
            stalled = "\n".join(await self.stalled_prs)
            oncall_handle = self.oncall_slack_handle
            # On Monday, post the new oncall.
            if self.oncall and datetime.date.today().weekday() == 0:
                oncall = f"Envoy maintainer on-call this week: {self.oncall}"
                await self.send_message(channel='#envoy-maintainer-oncall', text=oncall)
                await self.send_message(channel='#general', text=oncall)
            if not oncall_handle:
                await self.send_message(
                    channel='#envoy-maintainer-oncall',
                    text=(f"Unable to determine oncall <!here>"))
            else:
                await self.send_message(
                    channel='#envoy-maintainer-oncall', text=(f"Oncall now <@{oncall_handle}>"))
            await self.send_message(
                channel='#envoy-maintainer-oncall',
                text=(f"*'Unassigned' PRs* (PRs with no maintainer assigned)\n{unassigned}"))
            await self.send_message(
                channel='#envoy-maintainer-oncall',
                text=(f"*Stalled PRs* (PRs with review out-SLO, please address)\n{stalled}"))
            num_issues = await self.track_open_issues()
            await self.send_message(
                channel='#envoy-maintainer-oncall',
                text=(
                    f"*{num_issues} Untriaged Issues* (please tag and cc area experts)\n<{ISSUE_LINK}|{ISSUE_LINK}>"
                ))
            await self.send_message(
                channel='#envoy-maintainer-oncall',
                text=(f"*Pending Deployments* (workflow runs that need manual approval from maintainer)\n<{"https://github.com/envoyproxy/envoy/actions/workflows/request.yml?query=is%3Aaction_required"}>"))
            await self.send_message(
                channel='#envoy-ci',
                text=(
                    f"<@{oncall_handle}> please triage flakes per <{CI_TRIAGE_LINK} | instructions>\n"
                    f"See https://github.com/envoyproxy/envoy/commits/main/ for recent failures."))
        except SlackApiError as e:
            self.log.error(f"Unexpected error {e.response['error']}")

    def pr_message(self, age, pull):
        """Generate a pr message, bolding the time if it's out-SLO."""
        days = age.days
        hours = age.seconds // 3600
        markup = ("*" if age > self.slo_max else "")
        return (
            f"<{pull['html_url']}|{html.escape(pull['title'])}> has been waiting "
            f"{markup}{days} days {hours} hours{markup}")

    async def track_open_issues(self):
        response = await self.session.get(
            "https://api.github.com/repos/envoyproxy/envoy/issues?labels=triage")
        return len(await response.json())

    async def run(self):
        if not self.github_token and not self.dry_run:
            self.log.error("Missing GITHUB_TOKEN: please check github workflow configuration")
            return 1

        if not self.slack_bot_token and not self.dry_run and not self.report:
            self.log.error(
                "Missing SLACK_BOT_TOKEN: please export token from "
                f"{SLACK_EXPORT_URL}")
            return 1
        for problem in self.rotation_problems:
            self.log.error(problem)
        # Which fails pull requests, so that it is fixed there, but not the notifications.
        if self.rotation_problems and self.dry_run:
            return 1
        return await (self.report() if self.should_report else self.notify())

    async def report(self):
        report = dict(maintainers={}, shepherds={}, stalled=[])
        for maintainer, messages in (await self.maintainer_notifications).items():
            report["maintainers"][maintainer] = messages

        for shepherd, messages in (await self.shepherd_notifications).items():
            report["shepherds"][shepherd] = messages

        if stalled_pr_info := await self.stalled_prs:
            report["stalled"].append(stalled_pr_info)

        print(json.dumps(report))

    async def send_message(self, channel, text):
        self.log.notice(f"Slack message ({channel}):\n{text}")
        if self.dry_run:
            return
        await self.slack_client.chat_postMessage(channel=channel, text=text)

    async def _post_to_assignees(self, assignees, messages):
        for name, text in messages.items():
            # Only send texts if we have the slack UID
            if not (uid := assignees.get(name)):
                continue
            message = "\n".join(text)
            self.log.notice(f"Slack message ({name}):\n{message}")
            if self.dry_run:
                continue
            # Ship texts off to slack.
            try:
                response = await self.slack_client.conversations_open(users=uid, text="hello")
                channel_id = response["channel"]["id"]
                await self.slack_client.chat_postMessage(channel=channel_id, text=message)
            except SlackApiError as e:
                print(f"Unexpected error {e.response['error']}")


def main(*args):
    return RepoNotifier(*args)()


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
