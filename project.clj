(defproject cljn-datastar-demo "0.1-SNAPSHOT"
  :plugins [[org.jank-lang/lein-jank "2026.11-1"]]
  :middleware [leiningen.jank/middleware]
  ;; ./deps.sh fetches cljn-datastar; jank-build.bb adds its headers and libevent's pkg-config flags.
  :build-dependencies [[org.jank-lang.commons/jank-build "2026.10-1"]]
  :jank {:optimization-level 0}
  :source-paths ["src" "deps/cljn-datastar/src"]
  :main demo.core)
