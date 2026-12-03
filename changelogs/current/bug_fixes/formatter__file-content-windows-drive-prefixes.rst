Fixed ``%FILE_CONTENT(...)%`` path parsing on Windows so drive prefixes such as ``C:\`` or
``C:/`` in the file path and optional watch directory are preserved instead of split on ``:``.
