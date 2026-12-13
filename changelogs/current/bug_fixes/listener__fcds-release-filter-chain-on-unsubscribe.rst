Fixed worker threads keeping a filter chain from the Filter Chain Discovery Service (FCDS) after
its last listener unsubscribed. The workers held on to the filter chain, along with its network
filters, transport sockets and stats scopes, until an unrelated FCDS update happened. Envoy now
updates the workers as soon as the last subscriber goes away.
