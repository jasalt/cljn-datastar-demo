(defproject cljn-datastar-demo "0.1-SNAPSHOT"
  :plugins [[org.jank-lang/lein-jank "2026.10-1"]]
  :middleware [leiningen.jank/middleware]
  :jank {:include-dirs ["src"] :linked-libraries ["event"] :optimization-level 0}
  :main demo.core)
