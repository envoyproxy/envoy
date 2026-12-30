Fixed a use after free in the dynamic modules upstream HTTP TCP bridge. A module that sent non-terminal
response headers or data from one of its hooks reached the router inside the hook, so a route that retries
the status the module sent made the router destroy the bridge while the module still borrowed it. The
bridge now applies every response send a module makes during a hook, in order, after the hook returns.
A send a module makes after it ended the response is now dropped, so when a module ends the response twice
the first one wins, where the last one used to win.
