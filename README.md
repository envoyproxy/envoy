![Envoy Logo](https://github.com/envoyproxy/artwork/blob/main/PNG/Envoy_Logo_Final_PANTONE.png)

[Cloud-native high-performance edge/middle/service proxy](https://www.envoyproxy.io/)

Envoy is hosted by the [Cloud Native Computing Foundation](https://cncf.io) (CNCF). If you are a
company that wants to help shape the evolution of technologies that are container-packaged,
dynamically-scheduled and microservices-oriented, consider joining the CNCF. For details about who's
involved and how Envoy plays a role, read the CNCF
[announcement](https://www.cncf.io/blog/2017/09/13/cncf-hosts-envoy/).

[![CII Best Practices](https://bestpractices.coreinfrastructure.org/projects/1266/badge)](https://bestpractices.coreinfrastructure.org/projects/1266)
[![OpenSSF Scorecard](https://api.securityscorecards.dev/projects/github.com/envoyproxy/envoy/badge)](https://securityscorecards.dev/viewer/?uri=github.com/envoyproxy/envoy)
[![CLOMonitor](https://img.shields.io/endpoint?url=https://clomonitor.io/api/projects/cncf/envoy/badge)](https://clomonitor.io/projects/cncf/envoy)

## Documentation

* [Official documentation](https://www.envoyproxy.io/)
* [FAQ](https://www.envoyproxy.io/docs/envoy/latest/faq/overview)
* [Example documentation](https://github.com/envoyproxy/examples/)
* [Blog](https://medium.com/@mattklein123/envoy-threading-model-a8d44b922310) about the threading model
* [Blog](https://medium.com/@mattklein123/envoy-hot-restart-1d16b14555b5) about hot restart
* [Blog](https://medium.com/@mattklein123/envoy-stats-b65c7f363342) about stats architecture
* [Blog](https://medium.com/@mattklein123/the-universal-data-plane-api-d15cec7a) about universal data plane API
* [Blog](https://medium.com/@mattklein123/lyfts-envoy-dashboards-5c91738816b1) on Lyft's Envoy dashboards

## Related

* [data-plane-api](https://github.com/envoyproxy/data-plane-api): v2 API definitions as a standalone
  repository. This is a read-only mirror of [api](api/).
* [envoy-perf](https://github.com/envoyproxy/envoy-perf): Performance testing framework.
* [envoy-filter-example](https://github.com/envoyproxy/envoy-filter-example): Example of how to add new filters
  and link to the main repository.

## Contact

* [envoy-announce](https://groups.google.com/forum/#!forum/envoy-announce): Low frequency mailing
  list where we will email announcements only.
* [envoy-security-announce](https://groups.google.com/forum/#!forum/envoy-security-announce): Low frequency mailing
  list where we will email security related announcements only.
* [envoy-users](https://groups.google.com/forum/#!forum/envoy-users): General user discussion.
* [envoy-dev](https://groups.google.com/forum/#!forum/envoy-dev): Envoy developer discussion (APIs,
  feature design, etc.).
* [envoy-maintainers](https://groups.google.com/forum/#!forum/envoy-maintainers): Use this list
  to reach all core Envoy maintainers.
* [Twitter](https://twitter.com/EnvoyProxy/): Follow along on Twitter!
* [Slack](https://envoyproxy.slack.com/): Slack, to get invited go [here](https://www.envoyproxy.io/slack).
  * NOTE: Response to user questions is best effort on Slack. For a "guaranteed" response please email
    envoy-users@ per the guidance in the following linked thread.

Please see [this](https://groups.google.com/forum/#!topic/envoy-announce/l9zjYsnS3TY) email thread
for information on email list usage.

## Contributing

Contributing to Envoy is fun and modern C++ is a lot less scary than you might think if you don't
have prior experience. To get started:

* [Contributing guide](CONTRIBUTING.md)
* [Beginner issues](https://github.com/envoyproxy/envoy/issues?q=is%3Aopen+is%3Aissue+label%3Abeginner)
* [Build/test quick start using docker](ci#building-and-running-tests-as-a-developer)
* [Developer guide](DEVELOPER.md)
* Consider installing the Envoy [development support toolchain](https://github.com/envoyproxy/envoy/blob/main/support/README.md), which helps automate parts of the development process, particularly those involving code review.
* Please make sure that you let us know if you are working on an issue so we don't duplicate work!

## Community Meeting

The Envoy team has a scheduled meeting time twice per month on Tuesday at 9am PT. The public
Google calendar is [here](https://goo.gl/PkDijT).  The meeting will only be held
if there are agenda items listed in the [meeting
minutes](https://goo.gl/5Cergb).  Any member of the community should be able to
propose agenda items by adding to the minutes.  The maintainers will either confirm
the additions to the agenda, or will cancel the meeting within 24 hours of the scheduled
date if there is no confirmed agenda.

## Security

### Security Audit

There have been several third party engagements focused on Envoy security:
* In 2018 Cure53 performed a security audit, [full report](docs/security/audit_cure53_2018.pdf).
* In 2021 Ada Logics performed an audit on our fuzzing infrastructure with recommendations for improvements, [full report](docs/security/audit_fuzzer_adalogics_2021.pdf).

### Reporting security vulnerabilities

If you've found a vulnerability or a potential vulnerability in Envoy, please
[open a GitHub Security Advisory](https://github.com/envoyproxy/envoy/security/advisories/new).
This is the preferred reporting channel, as the reports can be triaged directly on GitHub.

Alternatively, you may email [envoy-security@googlegroups.com](mailto:envoy-security@googlegroups.com).

For further details please see our complete [security release process](SECURITY.md).

## Continuous integration

Whether CI passed on the newest commit of each branch which it has finished with, and how many of
the commits it ran on fully passed in the last 7 and 30 days. Supported release branches are added,
and the oldest removed, with each minor release.

| Branch | Status | Week | Month |
|--------|--------|------|-------|
| `main` | [![main CI](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/main/status.json&label=CI)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![main last week](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/main/week.json&label=last%20week)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![main last month](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/main/month.json&label=last%20month)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) |
| `release/v1.40` | [![release/v1.40 CI](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.40/status.json&label=CI)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![release/v1.40 last week](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.40/week.json&label=last%20week)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![release/v1.40 last month](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.40/month.json&label=last%20month)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) |
| `release/v1.39` | [![release/v1.39 CI](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.39/status.json&label=CI)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![release/v1.39 last week](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.39/week.json&label=last%20week)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![release/v1.39 last month](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.39/month.json&label=last%20month)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) |
| `release/v1.38` | [![release/v1.38 CI](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.38/status.json&label=CI)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![release/v1.38 last week](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.38/week.json&label=last%20week)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![release/v1.38 last month](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.38/month.json&label=last%20month)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) |
| `release/v1.37` | [![release/v1.37 CI](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.37/status.json&label=CI)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![release/v1.37 last week](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.37/week.json&label=last%20week)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) | [![release/v1.37 last month](https://img.shields.io/endpoint?url=https://storage.googleapis.com/envoy-cncf-postsubmit/stats/badge/release/v1.37/month.json&label=last%20month)](https://storage.googleapis.com/envoy-cncf-postsubmit/ci/index.html#/) |

### OSS fuzzing

[![Fuzzing Status](https://oss-fuzz-build-logs.storage.googleapis.com/badges/envoy.svg)](https://bugs.chromium.org/p/oss-fuzz/issues/list?sort=-opened&can=1&q=proj:envoy)

### ppc64le builds

Builds for the ppc64le architecture are not covered by the envoy security policy. The ppc64le architecture is currently best-effort and not maintained by the Envoy maintainers.

[![Jenkins](https://powerci.osuosl.org/buildStatus/icon?job=build-envoy-static-master&subject=ppc64le%20build)](https://powerci.osuosl.org/job/build-envoy-static-master/)

### Other builds

[![Jenkins](https://ibmz-ci.osuosl.org/buildStatus/icon?job=Envoy_IBMZ_CI&subject=s390x%20build)](https://ibmz-ci.osuosl.org/job/Envoy_IBMZ_CI/)

## Releases

For further details please see our [release process](https://github.com/envoyproxy/envoy/blob/main/RELEASES.md).
