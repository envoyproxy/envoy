Fixed a heap use-after-free in the init manager when its watcher destroyed the manager while targets were
still being initialized, for example when a warming listener was removed after a listen failure. The init
manager now also releases its target handles once it has asked every target to initialize, reducing memory
usage when many listeners register many init targets.
