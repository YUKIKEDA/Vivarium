using System;
using System.Collections;
using System.Collections.Generic;
using System.Collections.Immutable;
using System.Linq;

namespace Vivarium.Generator;

/// <summary>
/// Value-equatable immutable array wrapper suitable for Roslyn incremental generator pipelines on <c>netstandard2.0</c>.
/// </summary>
internal readonly struct EquatableArray<T> : IEquatable<EquatableArray<T>>, IEnumerable<T>
    where T : IEquatable<T>
{
    public static readonly EquatableArray<T> Empty = new(Array.Empty<T>());

    private readonly T[]? _array;

    private EquatableArray(T[]? array)
    {
        _array = array;
    }

    public int Length => _array?.Length ?? 0;

    public bool IsEmpty => Length == 0;

    public T this[int index] => (_array ?? Array.Empty<T>())[index];

    public static EquatableArray<T> From(IEnumerable<T>? items)
    {
        if (items is null)
        {
            return Empty;
        }

        if (items is T[] rawArr)
        {
            return rawArr.Length == 0 ? Empty : new EquatableArray<T>((T[])rawArr.Clone());
        }

        T[] materialized = items.ToArray();
        return materialized.Length == 0 ? Empty : new EquatableArray<T>(materialized);
    }

    public static EquatableArray<T> FromImmutable(ImmutableArray<T> items)
    {
        if (items.IsDefaultOrEmpty)
        {
            return Empty;
        }

        T[] copy = new T[items.Length];
        items.CopyTo(copy);
        return new EquatableArray<T>(copy);
    }

    public bool Equals(EquatableArray<T> other)
    {
        T[] a = _array ?? Array.Empty<T>();
        T[] b = other._array ?? Array.Empty<T>();
        if (ReferenceEquals(a, b))
        {
            return true;
        }

        if (a.Length != b.Length)
        {
            return false;
        }

        for (int i = 0; i < a.Length; i++)
        {
            if (!EqualityComparer<T>.Default.Equals(a[i], b[i]))
            {
                return false;
            }
        }

        return true;
    }

    public override bool Equals(object? obj) => obj is EquatableArray<T> other && Equals(other);

    public override int GetHashCode()
    {
        T[] arr = _array ?? Array.Empty<T>();
        unchecked
        {
            int hash = 17;
            for (int i = 0; i < arr.Length; i++)
            {
                hash = (hash * 31) + EqualityComparer<T>.Default.GetHashCode(arr[i]);
            }

            return hash;
        }
    }

    public static bool operator ==(EquatableArray<T> left, EquatableArray<T> right) => left.Equals(right);

    public static bool operator !=(EquatableArray<T> left, EquatableArray<T> right) => !left.Equals(right);

    public IEnumerator<T> GetEnumerator() => ((IEnumerable<T>)(_array ?? Array.Empty<T>())).GetEnumerator();

    IEnumerator IEnumerable.GetEnumerator() => GetEnumerator();
}
