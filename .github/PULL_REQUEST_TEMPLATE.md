## Summary

- What changed and why:

## Verification

- [ ] `make clean && make && make size` passes under the 150 KiB stripped binary budget
- [ ] `make test` passes (`test_unit` and `test_parity.sh`)
- [ ] `make asan` unit and parity tests pass with zero sanitizer errors
- [ ] `python3 tests/check_hygiene.py` passes (zero C comments, zero private references or secrets)
- [ ] Regression test added for bug fixes (confirmed failing before the fix, passing after)
- [ ] Raw before/after measurements included if this changes performance
- [ ] Docs, man page, or shell completions updated if CLI behavior changed
