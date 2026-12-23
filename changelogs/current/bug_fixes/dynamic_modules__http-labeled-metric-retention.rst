Fixed an HTTP dynamic module filter holding memory for every labeled metric it recorded until its
stream ended. Each labeled counter, gauge or histogram record from a filter kept its encoded label
values in a pool owned by the filter, so a long stream that recorded per message grew with every
record. The label values are now encoded for the one record and released when it returns.
