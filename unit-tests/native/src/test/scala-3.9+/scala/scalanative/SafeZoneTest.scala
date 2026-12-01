package scala.scalanative

import scala.language.experimental.captureChecking
import scala.util.{Failure, Success, Try}

import java.util.concurrent.atomic.AtomicInteger

import org.junit.Assert._
import org.junit.Test

import org.scalanative.testsuite.utils.AssertThrows.assertThrows

import scala.scalanative.junit.utils.AssumesHelper
import scala.scalanative.memory.SafeZone
import scala.scalanative.memory.SafeZone._
import scala.scalanative.runtime.SafeZoneAllocator.allocate

/* Test safe zone operations which are private to package `scala.scalanative`. */
class SafeZoneTest {

  @Test def `can get the handle of a safe zone`(): Unit = {
    SafeZone { sz ?=>
      assert(sz.handle != null)
    }
  }

  @Test def `report error when trying to allocate an instances in a closed safe zone`()
      : Unit = {
    case class A()
    assertThrows(
      classOf[IllegalStateException],
      SafeZone { sz ?=>
        sz.close()
        Try[A^{sz}].apply(allocate(sz, new A())) match {
          case Success(_) =>
            fail("Should not allocate instances in a closed safe zone.")
          case Failure(e: IllegalStateException) => ()
          case Failure(_)                        => fail("Unexpected error.")
        }
      }
    )
  }

  @Test def `concurrent safe zones do not share memory`(): Unit = {
    AssumesHelper.assumeMultithreadingIsEnabled()
    case class Cell(tag: Int, index: Int)
    val corrupted = new AtomicInteger(0)
    def worker(id: Int): Thread = new Thread(() => {
      var round = 0
      while (round < 50) {
        SafeZone { sz ?=>
          val cells = new Array[Cell^{sz}](1000 * (1 + round % 20))
          val tag = id * 1000003 + round
          var i = 0
          while (i < cells.length) {
            cells(i) = allocate(sz, new Cell(tag, i))
            i += 1
          }
          Thread.`yield`()
          i = 0
          while (i < cells.length) {
            if (cells(i).tag != tag || cells(i).index != i)
              corrupted.incrementAndGet()
            i += 1
          }
        }
        round += 1
      }
    })
    for (wave <- 0 until 2) {
      val threads = Seq.tabulate(8)(id => worker(wave * 8 + id))
      threads.foreach(_.start())
      threads.foreach(_.join())
    }
    assertEquals("corrupted cells", 0, corrupted.get())
  }
}
