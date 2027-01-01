(.[0] + .[1]) as $metadata
| .[2] as $catalog
| [.[3:][] | to_entries[]] as $configured
# A single selected target can register several extension names.
| INDEX($configured[]; .value) as $targets
| ($configured + ($catalog | to_entries | map(select($targets[.value]))))
| unique_by(.key, .value)
| map(
    .key as $name
    # Only use the published rating for the implementation it describes.
    | (if $catalog[$name] == .value then $metadata[$name].security_posture else null end) as $posture
    | select(($trusted_upstream != true or $posture != "robust_to_untrusted_downstream")
             and $posture != "robust_to_untrusted_downstream_and_upstream"
             and $posture != "data_plane_agnostic")
    | {name: $name, target: .value, security_posture: ($posture // "missing")}
  )
