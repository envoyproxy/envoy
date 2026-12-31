For C++ extensions, the stats APIs no longer give out owning pointers to stats, other than those of
``Stats::IsolatedStoreImpl``. This has no effect on configuration or on the exported stats.
Out-of-tree C++ code must be updated as follows:

* ``Stats::Store::counters()``, ``gauges()``, ``textReadouts()`` and ``histograms()`` are removed. Use
  ``forEachCounter()`` and the other ``forEach`` methods, or ``Stats::StatSnapshot`` or
  ``Stats::StoreSnapshot`` for code that reads the stats after the iteration.
* The function passed to ``Stats::Scope::iterate()`` and ``Stats::Store::iterate()`` now takes the
  stat by reference, for example ``Stats::Counter&`` rather than ``const Stats::CounterSharedPtr&``.
* ``Stats::RefcountPtr`` can no longer be constructed from a raw pointer outside the stats system. Use
  ``Stats::RefcountPtr<T>::make()`` to create a new object.
