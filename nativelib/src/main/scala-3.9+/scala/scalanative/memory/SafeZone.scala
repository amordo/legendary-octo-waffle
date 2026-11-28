package scala.scalanative.memory

import scala.annotation.implicitNotFound

import scala.scalanative.runtime.SafeZoneAllocator.allocate
import scala.scalanative.runtime.{
  Intrinsics, RawPtr, RawSize, SafeZoneAllocator
}
import scala.scalanative.unsafe.CSize
import scala.scalanative.unsigned.USize
import scalanative.unsigned._

import language.experimental.captureChecking

@implicitNotFound("Given method requires an implicit zone.")
trait SafeZone {

  /** Return this zone is open or not. */
  def isOpen: Boolean

  /** Return this zone is closed or not. */
  def isClosed: Boolean = !isOpen

  /** Require this zone to be open. */
  def checkOpen(): Unit = {
    if (!isOpen)
      throw new IllegalStateException(s"Zone ${this} is already closed.")
  }

  /** Allocates an object in this zone. The expression of obj must be an
   *  instance creation expression.
   */
  inline infix def alloc[T <: AnyRef](inline obj: T): T^{this} =
    allocate(this, obj)

  /** Frees allocations. This zone is not reusable once closed. */
  private[scalanative] def close(): Unit

  /** Return the handle of this zone. */
  private[scalanative] def handle: RawPtr

  /** The low-level implementation of allocation. This function shouldn't be
   *  inlined because it's directly called in the lowering phase.
   */
  @noinline
  private[scalanative] def allocImpl(cls: RawPtr, size: RawSize): RawPtr = {
    checkOpen()
    SafeZoneAllocator.Impl.alloc(handle, cls, size)
  }
}

object SafeZone {

  /** Run given function with a fresh zone and destroy it afterwards. */
  final def apply[T](f: (SafeZone^) ?=> T): T = {
    val sz: SafeZone^ = new MemorySafeZone(SafeZoneAllocator.Impl.open())
    try f(using sz)
    finally sz.close()
  }

  /* Allocates an object in the implicit zone. The expression of obj must be an instance creation expression. */
  inline def alloc[T <: AnyRef](inline obj: T)(using sz: SafeZone^): T^{sz} =
    allocate(sz, obj)

  /** Summon the implicit zone. */
  transparent inline def zone(using sz: SafeZone^): SafeZone^{sz} = sz

  private class MemorySafeZone(private var rawHandle: RawPtr)
      extends SafeZone {
    import Intrinsics._

    private[scalanative] def handle: RawPtr = rawHandle
    override def isOpen: Boolean = castRawPtrToLong(rawHandle) != 0L
    override def close(): Unit = {
      checkOpen()
      val zone = rawHandle
      rawHandle = castLongToRawPtr(0L)
      SafeZoneAllocator.Impl.close(zone)
    }

    @noinline
    override private[scalanative] def allocImpl(
        cls: RawPtr,
        size: RawSize
    ): RawPtr = {
      val zone = rawHandle
      // A closed zone has a null handle, checkOpen() then throws.
      if (castRawPtrToLong(zone) == 0L) checkOpen()
      val wordSize = castRawSizeToInt(sizeOf[RawPtr])
      // Mirrors `Zone` (zone/Zone.h) and `MemoryPage` (zone/MemoryPage.h).
      val page = loadRawPtr(elemRawPtr(zone, 2 * wordSize))
      if (castRawPtrToLong(page) != 0L) {
        val offsetPtr = elemRawPtr(page, wordSize)
        val offset = castRawSizeToLongUnsigned(loadRawSize(offsetPtr))
        val padded = (castRawSizeToLongUnsigned(size) + 7L) & ~7L
        val pageSize = castRawSizeToLongUnsigned(
          loadRawSize(elemRawPtr(page, 2 * wordSize))
        )
        if (offset + padded <= pageSize) {
          storeRawSize(offsetPtr, castLongToRawSize(offset + padded))
          // Free pages are zeroed, only the header has to be written.
          val obj = elemRawPtr(loadRawPtr(page), castLongToRawSize(offset))
          storeRawPtr(obj, cls)
          obj
        } else SafeZoneAllocator.Impl.alloc(zone, cls, size)
      } else SafeZoneAllocator.Impl.alloc(zone, cls, size)
    }
  }

}
