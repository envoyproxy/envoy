# The active build config may include contrib extensions.
.[0] as $config
| (.[1] + .[2]) as $metadata
| $config
| to_entries
| sort_by(.key)
| map(
    .key as $name
    | ($metadata[$name].security_posture // "missing") as $posture
    | select(($trusted_upstream != true or $posture != "robust_to_untrusted_downstream")
             and $posture != "robust_to_untrusted_downstream_and_upstream"
             and $posture != "data_plane_agnostic")
    | {name: $name, target: .value, security_posture: $posture}
  )
