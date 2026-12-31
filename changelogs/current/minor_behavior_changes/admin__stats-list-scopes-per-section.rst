The admin ``/stats`` endpoint now lists the stats scopes separately for text readouts, for counters
and gauges, and for histograms, rather than once per request, so that it does not hold deleted scopes
in memory while a slow client reads the response. If scopes are deleted or created during a request
for all types of stats, as when a cluster is updated, their stats can appear in only some of these
sections. Requests for a single type of stats, and the Prometheus format, are not affected.
