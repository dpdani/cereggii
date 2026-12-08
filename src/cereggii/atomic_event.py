import warnings

try:
    from cereggii import _cereggii
except ImportError as exc:  # building sdist (without compiled modules)

    class _DummyAtomicEvent:
        def __init__(self):
            print("dummy")

    AtomicEvent = _DummyAtomicEvent  # see https://github.com/dpdani/cereggii/issues/194
    warnings.warn(str(exc), stacklevel=1)  # "UserWarning: No module named 'cereggii'" is expected during sdist build

else:
    AtomicEvent = _cereggii.AtomicEvent
