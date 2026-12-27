#pragma once

#include <string>
#include <vector>

#include "envoy/common/optref.h"

#include "source/common/common/assert.h"

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Config {

// Delta xDS only. A many-to-many, bidirectional map between canonical resource names and the
// subscription keys that a resource sent under its canonical name answered through
// Resource.aliases, e.g. a VHDS virtual host requested by domain. A subscription key is either:
//  - an exact alias that was subscribed to by name, e.g. "foo" or "ns1/a", or
//  - the "<prefix>/*" glob key, e.g. "ns1/*", when an alias is covered by an active glob.
// Storing the glob key itself, rather than every alias it covered, lets both an exact and a glob
// unsubscribe be handled by a single forgetAlias() lookup.
//
// Entries are add-only (a union) while the resource lives: servers may omit Resource.aliases on
// later updates and heartbeats (e.g. VHDS, or a wildcard push), so an update without aliases must
// not drop the keys recorded before. Keys are forgotten only when the canonical resource is
// removed (forgetCanonical()) or when interest in the key is lost (forgetAlias()).
//
// Invariants: every key of one direction appears in the other, and no set is ever empty.
//
// It holds names only, never watches or versions; each owner decides which keys are worth
// recording and when to forget them.
class AliasMap {
public:
  // Records that 'canonical' answers 'alias'. Idempotent.
  void add(absl::string_view canonical, absl::string_view alias) {
    canonical_to_aliases_[canonical].emplace(alias);
    alias_to_canonicals_[alias].emplace(canonical);
  }

  // Returns the aliases recorded for 'canonical', or std::nullopt if there are none.
  OptRef<const absl::flat_hash_set<std::string>> aliasesFor(absl::string_view canonical) const {
    if (canonical_to_aliases_.empty()) {
      return std::nullopt;
    }
    const auto it = canonical_to_aliases_.find(canonical);
    if (it == canonical_to_aliases_.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  // Returns whether any canonical name is recorded for the subscription key 'alias'.
  bool hasAlias(absl::string_view alias) const {
    return !alias_to_canonicals_.empty() && alias_to_canonicals_.contains(alias);
  }

  // Forgets 'canonical' and every alias recorded for it, e.g. when the server removes the resource
  // or its TTL expires. A key left with no canonical name is forgotten too.
  void forgetCanonical(absl::string_view canonical) {
    if (canonical_to_aliases_.empty()) {
      return;
    }
    const auto aliases = canonical_to_aliases_.find(canonical);
    if (aliases == canonical_to_aliases_.end()) {
      return;
    }
    for (const absl::string_view alias : aliases->second) {
      eraseFrom(alias_to_canonicals_, alias, canonical);
    }
    canonical_to_aliases_.erase(aliases);
  }

  // Forgets the subscription key 'alias' (an exact alias or a "<prefix>/*" key) once nothing is
  // interested in it anymore. Returns the canonical names left with no recorded alias, which are
  // forgotten too: the caller decides whether something else still covers them (their own name, a
  // glob or the wildcard) or whether they are dropped. Canonical names that still answer another
  // recorded key are not returned.
  std::vector<std::string> forgetAlias(absl::string_view alias) {
    std::vector<std::string> orphans;
    if (alias_to_canonicals_.empty()) {
      return orphans;
    }
    const auto canonicals = alias_to_canonicals_.find(alias);
    if (canonicals == alias_to_canonicals_.end()) {
      return orphans;
    }
    for (const absl::string_view canonical : canonicals->second) {
      if (eraseFrom(canonical_to_aliases_, canonical, alias)) {
        orphans.emplace_back(canonical);
      }
    }
    alias_to_canonicals_.erase(canonicals);
    return orphans;
  }

private:
  using NameSetMap = absl::flat_hash_map<std::string, absl::flat_hash_set<std::string>>;

  // Erases 'value' from the set of 'key', and the set itself once empty. Returns whether the set
  // was erased.
  static bool eraseFrom(NameSetMap& map, absl::string_view key, absl::string_view value) {
    const auto it = map.find(key);
    ASSERT(it != map.end());
    it->second.erase(value);
    if (!it->second.empty()) {
      return false;
    }
    map.erase(it);
    return true;
  }

  NameSetMap canonical_to_aliases_;
  // The reverse index of canonical_to_aliases_.
  NameSetMap alias_to_canonicals_;
};

} // namespace Config
} // namespace Envoy
