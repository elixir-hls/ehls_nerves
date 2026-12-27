defmodule EHLS.Nerves.StorageTest do
  # one FPGA
  use ExUnit.Case, async: false
  alias EHLS.Nerves.{IO, Map}

  # c_src/model.h: 8 pages, one of them lost to the test of a circuit that never ends; two readers; the register 0 has one read a word, which the register 1 then holds
  @page 2 * 1024 * 1024
  @model_pages 8
  @map %Map{
    base: 0,
    size: 0x10000,
    identifier: "test",
    identifier_at: 0x8000,
    sys_clk_hz: 100_000_000,
    csrs: for(r <- 0..27, do: 4 * r),
    pipelines: 4,
    peek_stages: 4,
    regs: [0x2DC, 0x2E0, 0x208, 0x20C, 0x210, 0x230, 0x2E4],
    mems: [],
    ends: [],
    readers: for(n <- 0..1, do: for(r <- 0..4, do: 0x200 + 0x20 * n + 4 * r)),
    interrupt: 1
  }
  @size 2
  @hold 3
  @busy 4
  @busy1 5
  @write 6

  setup do
    :ok = attach()
    on_exit(&IO.detach/0)
  end

  defp attach(map \\ @map) do
    :ok = apply(IO, :attach, [~c"/dev/uio0" | Map.attach_args(map)])
    with {:ok, []} <- IO.interrupt(), do: :ok
  end

  # what came back is the data, and nobody keeps it; pages a process had come back a little after it
  defp load(readers, data, tries \\ 20) do
    answer =
      Task.async(fn ->
        try do
          case IO.storage_load(readers, data) do
            {:ok, there} -> if(there == data, do: :ok, else: :wrong)
            error -> error
          end
        catch
          :error, reason -> {:raised, reason}
        end
      end)
      |> Task.await()

    case answer do
      {:error, :enomem} when tries > 0 ->
        Process.sleep(5)
        load(readers, data, tries - 1)

      {:raised, reason} ->
        :erlang.error(reason)

      answer ->
        answer
    end
  end

  defp word(reader, at) do
    IO.reg_write(0, Bitwise.bsl(reader, 28) + at)
    IO.reg_read(1)
  end

  defp at(data, w), do: :binary.decode_unsigned(binary_part(data, 4 * w, 4), :little)

  defp same(reader, data) do
    n = div(byte_size(data), 4)
    for w <- [0, 1, div(n, 2), n - 1, 524_287, 524_288, 1_048_576], w < n, do: assert(word(reader, w) == at(data, w))
    assert word(reader, n) == 0
  end

  test "a place made without a name, given to one and to another" do
    {:ok, a} = IO.storage_make(1000)
    {:ok, b} = IO.storage_make(@page + 8)
    [da, db] = for {place, n} <- [{a, 1000}, {b, @page + 8}], d = :crypto.strong_rand_bytes(n), do: (:ok = IO.storage_set(place, 0, d); d)
    assert IO.storage_give([0], a) == :ok
    assert IO.storage_give([0], a) == :ok
    same(0, da)
    assert IO.storage_give([0, 1], b) == :ok
    same(0, db)
    same(1, db)
    assert IO.storage_give([1], a) == :ok
    same(1, da)
    same(0, db)
    assert IO.reg_read(@hold) == 0

    # after a new start the names have nothing
    :ok = IO.detach()
    assert {:ok, c} = IO.storage_make(8)
    assert_raise ErlangError, ~r/fpga_not_loaded/, fn -> IO.storage_give([0], c) end
    :ok = attach()
    assert word(0, 0) == 0
    assert IO.storage_give([0], a) == :ok
    same(0, da)
    assert_raise ArgumentError, fn -> IO.storage_make(0) end
    assert_raise ArgumentError, fn -> IO.storage_give([], a) end
    assert IO.storage_make(@page * 512 + 1) == {:error, :too_large}
  end

  test "read by the circuit as it was loaded, over its pages; other data in its place" do
    for n <- [4, 400, @page - 4, @page, @page + 4, 3 * @page + 1000] do
      data = :crypto.strong_rand_bytes(n)
      assert load([0], data) == :ok
      assert IO.reg_read(@hold) == 0
      same(0, data)
    end

    assert load([0], "") == :ok
    assert word(0, 0) == 0
  end

  test "two names on the same pages; the size is in bytes" do
    # 5 of the model's 8 pages: a copy for each would not fit
    data = :crypto.strong_rand_bytes(5 * @page)
    assert load([0, 1], data) == :ok
    same(0, data)
    same(1, data)
    # one of them with data of its own: the other keeps the pages
    other = :crypto.strong_rand_bytes(48)
    assert load([0], other) == :ok
    same(0, other)
    same(1, data)
    # nobody has the 5 pages any more
    assert load([1], other) == :ok
    assert load([0], :crypto.strong_rand_bytes(5 * @page)) == :ok
    assert IO.reg_read(@size) == 5 * @page
  end

  test "while one of them reads: busy, the old data kept, ranges taken again, no page lost" do
    data = :crypto.strong_rand_bytes(3 * @page)
    assert load([0, 1], data) == :ok

    for busy <- [@busy, @busy1], _ <- 1..4 do
      IO.reg_write(busy, 1)
      assert load([0, 1], :crypto.strong_rand_bytes(3 * @page)) == {:error, :busy}
      IO.reg_write(busy, 0)
    end

    assert IO.reg_read(@hold) == 0
    same(0, data)
    same(1, data)
  end

  test "no memory for it: the old data kept, and the pages there were given back" do
    data = :crypto.strong_rand_bytes(2 * @page)
    assert load([0], data) == :ok
    for _ <- 1..3, do: assert({:error, _} = load([0], :binary.copy(<<0>>, 7 * @page)))
    same(0, data)
    assert load([0], :crypto.strong_rand_bytes(5 * @page)) == :ok
  end

  test "detached while a circuit goes on reading: its page is kept, not given to others" do
    assert load([0], <<1, 2, 3, 4>>) == :ok
    IO.reg_write(@busy, 1)
    IO.detach()
    :ok = attach()
    # the 7 others
    assert {:error, _} = load([0], :binary.copy(<<7>>, 8 * @page))
    assert load([0], :binary.copy(<<7>>, 7 * @page)) == :ok
  end

  test "detached: the pages are given back" do
    all = :binary.copy(<<7>>, 7 * @page)

    for _ <- 1..3 do
      assert load([0, 1], all) == :ok
      IO.detach()
      assert catch_error(load([0], all)) == :fpga_not_loaded
      :ok = attach()
    end
  end

  test "the binary given back is the memory: it stays as it was, whatever comes after" do
    data = :crypto.strong_rand_bytes(@page + 12)
    {:ok, there} = IO.storage_load([0], data)
    assert load([0], <<1, 2, 3, 4>>) == :ok
    IO.detach()
    assert there == data
    :ok = attach()
    # its 2 pages are not free, one is lost to another test
    assert load([0], :binary.copy(<<7>>, 7 * @page)) == {:error, :enomem}
    assert byte_size(there) == byte_size(data)
  end

  # a circuit's write
  defp write(reader, at, v) do
    IO.reg_write(1, v)
    IO.reg_write(@write, Bitwise.bsl(reader, 28) + at)
  end

  defp place(users, bytes, tries \\ 20) do
    case IO.storage_new(users, bytes) do
      {:error, :enomem} when tries > 0 ->
        Process.sleep(5)
        place(users, bytes, tries - 1)

      answer ->
        answer
    end
  end

  test "a place the circuits write: all 0 at first, each side sees what the other wrote, beside it too" do
    {:ok, p} = place([0, 1], @page + 100)
    assert IO.reg_read(@size) == @page + 100
    for w <- [0, 100, 524_288, 524_312], do: assert(word(0, w) == 0)
    assert IO.storage_get(p, 0, @page + 100) == :binary.copy(<<0>>, @page + 100)
    # in one line of the caches: a circuit's word between the CPU's, over and over
    for i <- 1..5 do
      write(0, 17, 1000 + i)
      assert IO.storage_set(p, 62, <<i, i, i, i, i>>) == :ok
      assert IO.storage_set(p, 72, <<2000 + i::little-32>>) == :ok
      assert <<^i, ^i, ^i, ^i, ^i, 0, c::little-32, d::little-32>> = IO.storage_get(p, 62, 14)
      assert {c, d, word(0, 17), word(0, 18)} == {1000 + i, 2000 + i, 1000 + i, 2000 + i}
    end

    # over two pages, which lie apart
    data = :crypto.strong_rand_bytes(300_001)
    assert IO.storage_set(p, @page - 299_950, data) == :ok
    assert IO.storage_get(p, @page - 299_950, 300_001) == data
    write(0, 524_288, 7)
    assert IO.storage_get(p, @page - 4, 12) == binary_part(data, 299_946, 4) <> <<7::little-32>> <> binary_part(data, 299_954, 4)
    # in pieces
    long = :crypto.strong_rand_bytes(@page - 13)
    assert IO.storage_set(p, 77, long) == :ok
    assert IO.storage_get(p, 77, @page - 13) == long
    assert IO.storage_get(p, 77 + 262_100, 300) == binary_part(long, 262_100, 300)
    write(0, 524_288, 7)
    # what is not there
    for {at, n} <- [{@page + 100, 1}, {@page, 101}, {-1, 2}, {0, -1}, {0xFFFFFFFFFFFFFFFF, 2}], do: assert_raise(ArgumentError, fn -> IO.storage_get(p, at, n) end)
    assert_raise ArgumentError, fn -> IO.storage_set(p, @page + 99, <<1, 2>>) end
    assert_raise ArgumentError, fn -> IO.storage_get(make_ref(), 0, 1) end
    assert IO.storage_get(p, @page + 100, 0) == "" and IO.storage_set(p, @page + 100, "") == :ok
    # as it was, while a circuit has it under way; without the FPGA too
    IO.reg_write(@busy1, 1)
    assert IO.storage_new([0, 1], 100) == {:error, :busy}
    IO.reg_write(@busy1, 0)
    assert word(0, 524_288) == 7
    IO.detach()
    assert IO.storage_get(p, @page, 4) == <<7::little-32>>
    :ok = attach()
  end

  test "memory that is there already, by its address: the circuits', and never given back" do
    # every page the model has left (it stops at one that is nobody's), of which the first one is not known here
    {:ok, p} = Enum.find_value(32..1//-1, fn n -> with({:error, :enomem} <- IO.storage_new([1], n * @page), do: nil) end)
    assert IO.storage_set(p, 40, <<77::little-32>>) == :ok
    pages = for n <- 0..(@model_pages - 1), do: Bitwise.bsl(8 + n, 32) + 0x600000
    assert at = Enum.find(pages, &(IO.storage_at([0], &1, 4096) == :ok and word(0, 10) == 77))
    assert IO.storage_at([0], at, 4096) == :ok
    assert IO.reg_read(@size) == 4096
    write(0, 11, 78)
    assert IO.storage_get(p, 40, 8) == <<77::little-32, 78::little-32>>
    IO.reg_write(@busy1, 1)
    assert IO.storage_at([0, 1], at, 100) == {:error, :busy}
    IO.reg_write(@busy1, 0)
    # another in its place: the memory is still its owner's
    assert IO.storage_at([0], Enum.find(pages, &(&1 != at)), 4) == :ok
    assert IO.storage_get(p, 40, 8) == <<77::little-32, 78::little-32>>
    for {users, a, n} <- [{[], at, 4}, {[2], at, 4}, {[0], at + 4096, 4}, {[0], 0, 4}, {[0], -@page, 4}, {[0], at, 0}, {[0], at, -1}, {[0], 0xFFFFFFFFFFE00000, @page}],
        do: assert_raise(ArgumentError, fn -> IO.storage_at(users, a, n) end)

    assert IO.storage_at([0], at, 1024 * 1024 * 1024 + 1) == {:error, :too_large}
    # an address of more bits than the port has
    for a <- [Bitwise.bsl(1, 38) + @page, Bitwise.bsl(1, 38) - @page, Bitwise.bsl(1, 53) + @page] do
      assert IO.storage_at([0], a, 2 * @page) == {:error, :out_of_reach}
      assert IO.reg_read(@size) == 0
    end
  end

  test "EHLS.Nerves.Storage: by the name, as the build has it" do
    assert EHLS.Nerves.Storage.new(:screen, 100, at: 0x200000) == {:error, :not_used}

    Module.create(:hw_kernels, quote do
      def storage(:screen), do: [{0, [16]}, {0, [32]}]
      def storage(_), do: []
    end, Macro.Env.location(__ENV__))

    try do
      {:ok, _} = place([1], 4)
      # what the CPU had under the name is no longer there, unless it stays the circuits' too
      :persistent_term.put({EHLS.Storage, :screen}, {:place, {:words, :atomics.new(1, [])}, 4})
      assert EHLS.Nerves.Storage.new(:screen, 2 ** 64, at: 0x200000) == {:error, :too_large}
      assert [{0, 1}] |> EHLS.Stream.read(:screen, 32) |> Enum.to_list() == [[0]]
      assert EHLS.Nerves.Storage.new(:screen, 100, at: Bitwise.bsl(8, 32) + 0x600000) == :ok
      assert IO.reg_read(@size) == 100
      assert_raise ArgumentError, fn -> [{0, 1}] |> EHLS.Stream.read(:screen, 32) |> Enum.to_list() end
      assert EHLS.Nerves.Storage.new(:other, 100, at: 0x200000) == {:error, :not_used}
      assert_raise ArgumentError, ~r/0x200400\): the address is no multiple/, fn -> EHLS.Nerves.Storage.new(:screen, 100, at: 0x200400) end
    after
      :code.purge(:hw_kernels)
      :code.delete(:hw_kernels)
      :code.purge(:hw_kernels)
    end
  end

  test "places and users that are none" do
    for {users, bytes} <- [{[], 4}, {[2], 4}, {[{0, 4}], 4}, {[0], 0}, {[0], -1}, {[0], "abcd"}, {:v, 4}],
        do: assert_raise(ArgumentError, fn -> IO.storage_new(users, bytes) end)

    assert IO.storage_new([0], 1024 * 1024 * 1024 + 1) == {:error, :too_large}
  end

  test "several processes writing side by side in one line of the caches, a circuit's words read meanwhile" do
    {:ok, p} = place([0], 256)

    for i <- 0..15 do
      Task.async(fn ->
        for v <- 1..200 do
          :ok = IO.storage_set(p, 4 * i, <<v::little-32>>)
          assert IO.storage_get(p, 4 * i, 4) == <<v::little-32>>
        end
      end)
    end
    |> Task.await_many(30_000)

    assert for(i <- 0..15, do: word(0, i)) == List.duplicate(200, 16)
  end

  test "readers and sizes that are none" do
    for {readers, data} <- [
          {[], <<0::32>>},
          {[{2, 4}], <<0::32>>},
          {[2], <<0::32>>},
          {[0, -1], <<0::32>>},
          {[0 | 1], <<0::32>>},
          {:model, <<0::32>>}
        ] do
      assert_raise ArgumentError, fn -> load(readers, data) end
    end
  end

  test "circuits with no CPU end and no events" do
    :ok = attach(%{@map | csrs: Enum.map(@map.csrs, &if(&1 < 80, do: &1)), interrupt: nil})
    data = :crypto.strong_rand_bytes(400)
    assert load([0], data) == :ok
    same(0, data)
  end

  test "the FPGA taken out and put back while others load: nothing lost, nothing given to the wrong one" do
    loads =
      for i <- 1..2 do
        Task.async(fn ->
          for _ <- 1..60 do
            try do
              load([i - 1], :binary.copy(<<i>>, 2 * @page))
            rescue
              e in ErlangError -> e.original
            end
          end
        end)
      end

    for _ <- 1..60 do
      IO.detach()
      :ok = attach()
    end

    assert loads
           |> Task.await_many(30_000)
           |> List.flatten()
           |> Enum.uniq()
           |> Enum.all?(&(&1 in [:ok, :fpga_not_loaded, {:error, :enomem}]))

    # every page is there
    assert load([0, 1], "") == :ok
    assert load([0], :binary.copy(<<7>>, 7 * @page)) == :ok
  end

  test "several processes loading at once: each time one's data as a whole" do
    datas = for i <- 1..4, do: :binary.copy(<<i>>, 4 * 1000)

    datas
    |> Enum.map(fn d ->
      Task.async(fn -> for _ <- 1..100, do: assert(load([0, 1], d) == :ok) end)
    end)
    |> Task.await_many(30_000)

    assert [w] = for(n <- 0..1, a <- [0, 500, 999], do: word(n, a)) |> Enum.uniq()
    assert <<w::little-32>> in Enum.map(datas, &binary_part(&1, 0, 4))
  end
end
