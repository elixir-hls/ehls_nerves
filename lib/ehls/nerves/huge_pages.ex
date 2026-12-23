defmodule EHLS.Nerves.HugePages do
  @moduledoc false
  # The kernel's huge pages of 2 MiB, which the DMA engines read and write: one piece of physical memory each.

  @dir "/sys/kernel/mm/hugepages/hugepages-2048kB"

  @doc """
  What `take` gives, with the kernel having `n` pages free for it: as many more set aside as are missing. One caller at a
  time, so that none takes another's. What is free beyond before goes back to the kernel: what `take` did not use, or gave
  up for what it took. Without such a kernel (a test on a computer) `take` finds out itself.
  """
  def with_free(n, take) do
    if File.dir?(@dir) and writable?() do
      :global.trans({__MODULE__, self()}, fn -> set_aside(n, take) end, [node()])
    else
      take.()
    end
  end

  defp writable?,
    do: match?({:ok, %{access: a}} when a in [:write, :read_write], File.stat(Path.join(@dir, "nr_hugepages")))

  defp set_aside(n, take) do
    before = count("free_hugepages")
    if n > before, do: resize(n - before)

    try do
      free = count("free_hugepages")
      if free >= n, do: take.(), else: {:error, {:huge_pages, needed: n, free: free}}
    after
      over = count("free_hugepages") - before
      if over > 0, do: resize(-over)
    end
  end

  defp resize(by), do: File.write!(Path.join(@dir, "nr_hugepages"), "#{count("nr_hugepages") + by}")

  defp count(name), do: @dir |> Path.join(name) |> File.read!() |> String.trim() |> String.to_integer()
end
