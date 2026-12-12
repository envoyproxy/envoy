Fixed a hot restart race in which a gauge that is not transferred across hot restart (marked
``NeverImport``), such as a Lua filter's gauge, could report the old process's value added to its
own until the old process was terminated, if a worker created the gauge while the new process was
merging the old process's stats.
