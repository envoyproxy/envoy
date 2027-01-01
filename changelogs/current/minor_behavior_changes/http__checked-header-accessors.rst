Header map accessors such as ``Path()`` and ``getInline()`` now return ``CheckedOptRef`` instead of a
``const HeaderEntry*``. In extensions, ``auto*`` has to become ``auto``, and an override of an accessor or a
``?:`` that mixes the result with a raw pointer needs the new type. In the HTTP filters of this
repository, Clang builds now refuse code that uses the result without testing that the header exists.
Other repositories can turn that on with ``-Wconsumed``. Private code kept under
``source/extensions/filters/http`` can turn it off with ``--per_file_copt=<regex>@-Wno-consumed``.
