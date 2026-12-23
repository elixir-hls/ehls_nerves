defmodule EHLS.Nerves.HugePages do
  @moduledoc false
  # The kernel's huge pages of 2 MiB, which the DMA engines read and write: one piece of physical memory each.

  @dir "/sys/kernel/mm/hugepages/hugepages-2048kB"

  @doc """
  What `take` gives, with the kernel having `n` pages free for it: as many more set aside as are missing. One caller at a
  time, so that none takes another's. Without such a kernel (a test on a computer) `take` finds out itself.
  """
  def with_free(0, take), do: take.()

  def with_free(n, take) do
    :global.trans({__MODULE__, self()}, fn -> with(:ok <- free(n), do: take.()) end, [node()])
  end

  defp free(n) do
    if File.dir?(@dir) and writable?(), do: set_aside(n), else: :ok
  end

  defp writable?,
    do: match?({:ok, %{access: a}} when a in [:write, :read_write], File.stat(Path.join(@dir, "nr_hugepages")))

  defp set_aside(n) do
    missing = n - count("free_hugepages")
    if missing > 0, do: File.write!(Path.join(@dir, "nr_hugepages"), "#{count("nr_hugepages") + missing}")
    free = count("free_hugepages")
    if free >= n, do: :ok, else: {:error, {:huge_pages, needed: n, free: free}}
  end

  defp count(name), do: @dir |> Path.join(name) |> File.read!() |> String.trim() |> String.to_integer()
end
