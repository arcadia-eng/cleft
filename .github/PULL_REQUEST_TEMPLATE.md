- [ ] `make clean && make && make size` passes under the 150 KiB binary budget
- [ ] `make test` passes (`test_unit` and `test_parity.sh`)
- [ ] `make asan` unit and parity tests pass with no sanitizer errors
- [ ] `python3 tests/check_hygiene.py` passes (no C comments, no secrets or private paths)
- [ ] Docs, manpage, or completions updated if CLI behavior changed

Notes for reviewers:
