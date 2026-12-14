# The on-call rotation

`rotation.yaml` is who is on-call for Envoy: the maintainers in `rotation`, for a week each from
`start_date`, in turn, by GitHub login. The weeks are from midnight UTC.

- When it changes on `main`, the `Envoy/CI report` workflow publishes it to the postsubmit bucket,
  within 15 minutes, as what the [CI site](https://www.envoyproxy.io/ci/#/oncall)
  shows, and as [a calendar](https://storage.googleapis.com/envoy-cncf-postsubmit/oncall/rotation.ics)
  which can be subscribed to.
- `//tools/repo:notify` reads it to say who is on-call in Slack. Everyone in it must be a
  maintainer with a Slack id in `//:reviewers.yaml`, and the maintainers in it must be those in
  `//:OWNERS.md` (its senior maintainers and maintainers), which pull requests are checked for.

## Swapping days

Add an override to `rotation.yaml`, by hand:

```yaml
overrides:
- start_date: 2026-03-01
  duration_days: 3
  oncall: someone
  reason: Why, which is optional
```

## Changing who is in it

With `oncall`, which is released with the [toolshed](https://github.com/envoyproxy/toolshed)'s
bins (`oncall-<version>-amd64`), and is built from its `rust/ci-site`
(`cargo build --release --bin oncall`):

```console
$ oncall add tools/oncall/rotation.yaml someone
$ oncall replace tools/oncall/rotation.yaml someone someone-else
$ oncall remove tools/oncall/rotation.yaml someone [--substitute someone-else] [--dirty]
$ oncall who tools/oncall/rotation.yaml [2026-03-01]
```

These keep who is on-call soon as it was. Someone who is added is last: their first week is after
everyone else's next. Someone who is removed, and whose next week is within 8 weeks, needs a
substitute for it, and nobody else's week moves until after it. `--dirty` lets those weeks move
instead, each up a week.

The rotation, its overrides and these rules are as proposed in #43771.
