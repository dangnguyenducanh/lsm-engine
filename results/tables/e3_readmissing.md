| engine | params | ops_per_sec_median | p99_us | bloom_fpr |
|---|---|---|---|---|
| leveldb | bloom=0 | 368500.0 | 5.216 |  |
| lsm | bloom=0 | 244400.0 | 7.264 |  |
| leveldb | bloom=10 | 653500.0 | 2.992 |  |
| lsm | bloom=10 | 895200.0 | 3.152 | 0.00821 |
| lsm | bloom=16 | 786200.0 | 2.608 | 0.00045 |
| lsm | bloom=5 | 695400.0 | 4.32 | 0.09188 |
