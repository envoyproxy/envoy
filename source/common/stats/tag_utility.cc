#include "source/common/stats/tag_utility.h"

#include "source/common/config/well_known_names.h"
#include "source/common/stats/symbol_table.h"

namespace Envoy {
namespace Stats {
namespace TagUtility {
namespace {

// Builds the name-vector for a flat name with tag values interleaved after it.
StatNameVec nameAndTags(StatName tagged_prefix, StatName name, StatNameTagSpan name_tags) {
  StatNameVec stat_names;
  stat_names.reserve(2 + 2 * name_tags.size());
  stat_names.emplace_back(tagged_prefix);
  stat_names.emplace_back(name);

  for (const auto& tag : name_tags) {
    stat_names.emplace_back(tag.first);
    stat_names.emplace_back(tag.second);
  }

  return stat_names;
}

} // namespace

TagStatNameJoiner::TagStatNameJoiner(StatName prefix, StatName stat_name,
                                     std::optional<StatNameTagSpan> stat_name_tags,
                                     SymbolTable& symbol_table)
    : tag_extracted_name_joined_(true), stat_name_tags_(stat_name_tags) {
  prefix_joiner_.join({prefix, stat_name}, symbol_table);
  tag_extracted_name_ = prefix_joiner_.statName();

  if (stat_name_tags.has_value() && !stat_name_tags->empty()) {
    full_name_joiner_.join(nameAndTags({}, tag_extracted_name_, *stat_name_tags), symbol_table);
    name_with_tags_ = full_name_joiner_.statName();
  } else {
    name_with_tags_ = tag_extracted_name_;
  }
}

TagStatNameJoiner::TagStatNameJoiner(StatName prefix, StatNameTagSpan prefix_tags,
                                     StatName tagged_prefix, StatName name,
                                     StatNameTagSpan name_tags, StatName tagged_name,
                                     SymbolTable& symbol_table)
    : prefix_(prefix), name_(name), prefix_tags_(prefix_tags), name_tags_(name_tags),
      symbol_table_(&symbol_table) {
  // Only the flat name is joined here, as it is all a lookup of an existing stat needs. The
  // tag-extracted name and the effective tags are built on first use.
  if (prefix_tags.empty() && name_tags.empty()) {
    // No tags: the tagged prefix and tagged name are strictly the same as the tag-extracted
    // prefix and tag-extracted name, respectively. In this case we can skip joining and just
    // reuse the tag-extracted name as the tagged (full) name.
    name_with_tags_ = tagExtractedName();
    return;
  }

  if (name_tags.empty()) {
    // We have prefix tags but no name tags. The stat full tagged name can be derived by joining the
    // scope's tagged prefix with the tag-extracted name -- no additional tag values to interleave.
    full_name_joiner_.join({tagged_prefix, name}, symbol_table);
    name_with_tags_ = full_name_joiner_.statName();
    return;
  }

  if (!tagged_name.empty()) {
    // The caller has provided an explicit tagged name. Join the scope's tagged prefix with the
    // provided tagged name to get the final flat name.
    full_name_joiner_.join({tagged_prefix, tagged_name}, symbol_table);
    name_with_tags_ = full_name_joiner_.statName();
    return;
  }

  // The last case is that we have name tags but no explicit tagged name. Join the tagged prefix,
  // tag-extracted name and name tags together to derive the stat full tagged name.
  full_name_joiner_.join(nameAndTags(tagged_prefix, name, name_tags), symbol_table);
  name_with_tags_ = full_name_joiner_.statName();
}

StatName TagStatNameJoiner::tagExtractedName() const {
  if (!tag_extracted_name_joined_) {
    // The final tag-extracted name never includes tag values: it is the scope's tag-extracted
    // prefix joined with the stat's tag-extracted name.
    prefix_joiner_.join({prefix_, name_}, *symbol_table_);
    tag_extracted_name_ = prefix_joiner_.statName();
    tag_extracted_name_joined_ = true;
  }
  return tag_extracted_name_;
}

std::optional<StatNameTagSpan> TagStatNameJoiner::effectiveTags() const {
  if (stat_name_tags_.has_value()) {
    return stat_name_tags_;
  }
  if (prefix_tags_.empty()) {
    return name_tags_.empty() ? std::nullopt : std::optional<StatNameTagSpan>(name_tags_);
  }
  if (name_tags_.empty()) {
    return prefix_tags_;
  }
  // Effective tags = prefix tags (inherited from the scope) + name tags (provided by the caller).
  if (effective_tags_.empty()) {
    effective_tags_.reserve(prefix_tags_.size() + name_tags_.size());
    effective_tags_.insert(effective_tags_.end(), prefix_tags_.begin(), prefix_tags_.end());
    effective_tags_.insert(effective_tags_.end(), name_tags_.begin(), name_tags_.end());
  }
  return StatNameTagSpan(effective_tags_);
}

bool isTagValueValid(absl::string_view name) {
  return Config::doesTagNameValueMatchInvalidCharRegex(name);
}

bool isTagNameValid(absl::string_view value) {
  for (const auto& token : value) {
    if (!absl::ascii_isalnum(token)) {
      return false;
    }
  }
  return true;
}

} // namespace TagUtility
} // namespace Stats
} // namespace Envoy
