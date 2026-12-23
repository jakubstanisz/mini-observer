// Reads one number per line, writes the RollingMad score per line (0 while warming up).
// Lets eval/evaluate.py measure the code the server runs. Usage: anomaly_scores WINDOW
#include <cstdio>
#include <cstdlib>

#include "query/anomaly.hpp"

int main(int argc, char** argv) {
    const int window = argc == 2 ? std::atoi(argv[1]) : 0;
    if (window < 4) {
        std::fprintf(stderr, "usage: anomaly_scores WINDOW  (at least 4)\n");
        return 2;
    }
    mobs::RollingMad detector(static_cast<std::size_t>(window));
    for (double v; std::scanf("%lf", &v) == 1;) std::printf("%.6g\n", detector.next(v).score);
}
