Fixed the dynamic modules HTTP filter leaving the HTTP callouts and streams a module started from its
filter constructor running after the filter was destroyed, when the module failed to create the filter,
such as a Go filter factory whose ``Create`` panicked.
