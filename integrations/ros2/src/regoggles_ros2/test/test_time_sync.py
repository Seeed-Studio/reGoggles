from regoggles_ros2.time_sync import Anchor, AnchorStore, OffsetTimeMapper


def test_anchor_maps_boottime_to_epoch():
    anchor = Anchor(boottime_ns=1_000_000_000, epoch_ms=1_700_000_000_000)
    assert anchor.to_epoch_ns(1_500_000_000) == 1_700_000_000_500_000_000
    # One second of device boottime is one second of epoch.
    assert anchor.to_epoch_ns(2_000_000_000) - anchor.to_epoch_ns(1_000_000_000) == 1_000_000_000


def test_anchor_store_requires_anchor():
    store = AnchorStore()
    try:
        store.to_epoch_ns(1)
    except RuntimeError:
        pass
    else:
        raise AssertionError("expected RuntimeError without an anchor")
    store.update_from_info({"anchor": {"boottime_ns": 10, "epoch_ms": 20}})
    assert store.to_epoch_ns(10) == 20_000_000


def test_offset_mapper_single_pair_and_least_squares():
    mapper = OffsetTimeMapper()
    assert mapper.map(100) is None
    mapper.add_pair(1_000, 5_000_000)
    assert mapper.map(1_500) == 5_000_500
    # Two consistent pairs keep a slope of 1 and the same offset.
    mapper.add_pair(2_000, 5_001_000)
    assert mapper.map(3_000) == 5_002_000
    assert mapper.offset_ns() == 5_001_000 - 2_000


def test_offset_mapper_reset_starts_a_new_epoch():
    mapper = OffsetTimeMapper()
    mapper.add_pair(10_000_000_000, 50_000_000_000)
    assert mapper.last_stream_ns() == 10_000_000_000
    mapper.reset()
    assert not mapper.ready()
    assert mapper.last_stream_ns() is None
    # New stream numbers PTS from zero; it must not inherit the old offset.
    mapper.add_pair(0, 90_000_000_000)
    assert mapper.map(33_000_000) == 90_033_000_000