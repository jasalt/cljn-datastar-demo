(require '[jank.build.pkg-config :refer [pkg-config]])

;; cljn-datastar.http includes cljn_datastar/server.hpp; run ./deps.sh first.
(println (str "jank-build::include-dir=" (:src-dir *input*) "/deps/cljn-datastar/src"))
(println "jank-build::rerun-if-changed=jank-build.bb")
(pkg-config *input* "libevent")
