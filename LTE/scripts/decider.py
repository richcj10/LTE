Import("env")

# Copied from the ESP32PLC project (scripts/decider.py): faster up-to-date checks.
#
# implicit_cache: SCons re-reads the #include lines of every source and header
# on every build to rebuild the dependency tree. This keeps that tree between
# builds and only re-reads files that changed. A header edit still rebuilds
# every file that includes it. Only corner case: a NEW header that shadows an
# existing one of the same name on the include path -- do a Clean in VS Code if
# you ever do that.
env.SetOption("implicit_cache", 1)

# MD5-timestamp: only re-hash files whose timestamp moved; a real edit is still
# caught by its content hash.
env.Decider("MD5-timestamp")
