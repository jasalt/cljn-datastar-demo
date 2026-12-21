(defproject cljn-datastar-demo "0.1-SNAPSHOT"
  :dependencies [[org.jank-lang.commons/cpp-httplib-sys "2026.10-1"]]
  :plugins [[org.jank-lang/lein-jank "2026.10-1"]]
  :middleware [leiningen.jank/middleware]
  :jank {:include-dirs ["src"] :optimization-level 0}
  :main demo.core)
