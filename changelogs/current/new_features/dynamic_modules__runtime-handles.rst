dynamic_modules: added a borrowed runtime handle and handle-based boolean, integer, and number
getters for live reads on Envoy worker threads. The unreleased string getter now also takes a
runtime handle. Existing boolean, integer, and number callbacks retain their original behavior.
