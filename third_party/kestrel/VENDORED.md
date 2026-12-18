# vendored from kestrel

These files are copied unmodified from [kartik4gupta/kestrel](https://github.com/kartik4gupta/kestrel)
at commit `fb664d0`: the Raft node, the storage interface, the
order book and the replicated exchange state machine. The lab runs this exact code, so a plan
that is safe here is safe for the same reasons on the real cluster.

To update: copy `src/kestrel/{common,engine,raft}/*` for the files listed here and rerun the tests.
