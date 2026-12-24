# SPDX-FileCopyrightText: 2023-present dpdani <git@danieleparmeggiani.me>
#
# SPDX-License-Identifier: Apache-2.0

import warnings

try:
    from cereggii import _cereggii
except ImportError as exc:  # building sdist (without compiled modules)

    class _DummyAtomicDict:
        def __init__(self):
            print("dummy")

    class _DummyAtomicDictSnapshot:
        def __init__(self):
            print("dummy")

    AtomicDict = _DummyAtomicDict  # see https://github.com/dpdani/cereggii/issues/194
    AtomicDictSnapshot = _DummyAtomicDictSnapshot
    warnings.warn(str(exc), stacklevel=1)  # "UserWarning: No module named 'cereggii'" is expected during sdist build

else:
    AtomicDict = _cereggii.AtomicDict
    AtomicDictSnapshot = _cereggii.AtomicDictSnapshot
