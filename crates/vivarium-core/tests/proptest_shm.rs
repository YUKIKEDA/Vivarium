//! Property-based tests verifying `ShmArena::export_dlpack` rejects unsafe `TensorRef` inputs.

use proptest::prelude::*;
use vivarium_core::shm::{BlobRef, DType, ShmArena, TensorRef};

/// Strategy generating all supported scalar [`DType`] variants.
fn dtype_strategy() -> impl Strategy<Value = DType> {
    prop_oneof![
        Just(DType::Bool),
        Just(DType::I8),
        Just(DType::U8),
        Just(DType::I16),
        Just(DType::U16),
        Just(DType::F16),
        Just(DType::Bf16),
        Just(DType::I32),
        Just(DType::U32),
        Just(DType::I64),
        Just(DType::U64),
        Just(DType::F32),
        Just(DType::F64),
    ]
}

proptest! {
    #![proptest_config(ProptestConfig::with_cases(128))]

    /// Feeds arbitrary shapes, strides, offsets, and dtypes into `export_dlpack` without panicking.
    #[test]
    fn export_dlpack_never_panics_and_rejects_invalid_layouts(
        dtype in dtype_strategy(),
        shape in prop::collection::vec(-4i64..=64, 0..=4),
        byte_strides in prop::collection::vec(-32i64..=256, 0..=5),
        offset_bytes in 0u64..=128,
        slice_len in 0u64..=96,
    ) {
        let arena = ShmArena::new(None, 1024 * 1024, 1024 * 1024);
        let (blob, _pin) = arena.alloc_blob(64, false, None).expect("alloc blob");
        let tref = TensorRef {
            blob: BlobRef {
                offset_bytes,
                byte_length: slice_len,
                ..blob
            },
            dtype,
            shape: shape.clone(),
            byte_strides: byte_strides.clone(),
        };

        let elem_size = dtype.byte_size() as i64;
        let out_of_bounds = offset_bytes.saturating_add(slice_len) > 64;
        let invalid_shape = shape.iter().any(|&d| d < 0);
        let invalid_strides = byte_strides.len() != shape.len()
            || byte_strides.iter().any(|&s| s < 0 || s % elem_size != 0);
        let invalid_offset = offset_bytes % (elem_size as u64) != 0;
        let span_exceeds_slice = !invalid_shape
            && !invalid_strides
            && !shape.contains(&0)
            && shape
                .iter()
                .zip(byte_strides.iter())
                .try_fold(0u64, |acc, (&dim, &stride)| {
                    if dim <= 1 {
                        return Some(acc);
                    }
                    let span = ((dim - 1) as u64).checked_mul(stride as u64)?;
                    acc.checked_add(span)
                })
                .and_then(|m| m.checked_add(elem_size as u64))
                .is_none_or(|req| req > slice_len);

        let result = arena.export_dlpack(&tref);
        // Any out-of-bounds slice, negative extent, length mismatch, unaligned offset/stride, or span overflow must fail.
        if out_of_bounds || invalid_shape || invalid_strides || invalid_offset || span_exceeds_slice {
            prop_assert!(result.is_err(), "expected Err for {:?}", tref);
        } else {
            prop_assert!(result.is_ok(), "expected Ok for {:?}, got {:?}", tref, result);
        }
        if let Ok(managed) = result {
            // Release any successfully exported DLManagedTensor via its deleter to avoid leaking pins.
            // SAFETY: `managed` was just returned by `export_dlpack` and has not been consumed yet.
            unsafe {
                if let Some(deleter) = (*managed).deleter {
                    deleter(managed);
                }
            }
        }
    }

    /// Rejects arbitrary strings that are not one of the canonical dtype wire tokens.
    #[test]
    fn dtype_parse_rejects_unknown_tokens(raw in "[a-z0-9_]{1,12}") {
        const KNOWN: &[&str] = &[
            "bool", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f16", "bf16", "f32",
            "f64",
        ];
        let parsed = DType::parse(&raw);
        if KNOWN.contains(&raw.as_str()) {
            prop_assert_eq!(parsed.expect("known dtype").as_str(), raw.as_str());
        } else {
            prop_assert!(parsed.is_err(), "expected unknown dtype error for {raw}");
        }
    }
}
