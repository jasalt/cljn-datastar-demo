(require '[jank.build.pkg-config :refer [pkg-config]])

;; demo.http includes demo/server.hpp from src/.
(println (str "jank-build::include-dir=" (:src-dir *input*) "/src"))
(println "jank-build::rerun-if-changed=jank-build.bb")
(pkg-config *input* "libevent")
