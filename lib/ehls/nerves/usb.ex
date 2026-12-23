defmodule EHLS.Nerves.USB do
  @moduledoc """
  USB devices on the processor's ports, as Linux has set them up: finding one and its control transfers, by the CPU. A
  device's bulk endpoint can go straight into a circuit; the board's package has the block for that (`EHLS.KR260.USB`).

      {:ok, dev} = EHLS.Nerves.USB.open(0x0BDA, 0x2838)
      {:ok, <<_>>} = EHLS.Nerves.USB.control_in(dev, 0xC0, 0, 0x0120, 0x000A, 1)

  A request whose recipient is the device works beside whatever has its interfaces.
  """
  @on_load :load_nif
  @enforce_keys [:bus, :device, :file]
  defstruct @enforce_keys

  @type t :: %__MODULE__{bus: pos_integer, device: pos_integer, file: reference}

  @doc false
  # as EHLS.Nerves.IO's: built for the board, it does not load on the host
  def load_nif do
    with {:error, reason} <- :erlang.load_nif(:filename.join(:code.priv_dir(:ehls_nerves), ~c"ehls_usbfs"), 0),
         do: :persistent_term.put({__MODULE__, :not_loaded}, reason)
  end

  defp not_loaded, do: :erlang.nif_error({:nif_not_loaded, :persistent_term.get({__MODULE__, :not_loaded}, nil)})

  @doc false
  def open_file(_path), do: not_loaded()
  @doc false
  def control(_file, _type, _request, _value, _index, _data_or_length, _timeout), do: not_loaded()

  @doc "The devices there are: `%{vendor: _, product: _, bus: _, device: _, port: \"1-1.3\"}`."
  def devices(sys \\ "/sys/bus/usb/devices") do
    for dir <- sys |> Path.join("*") |> Path.wildcard() |> Enum.sort(),
        [vendor, product, bus, device] <- [
          for(
            {name, base} <- [{"idVendor", 16}, {"idProduct", 16}, {"busnum", 10}, {"devnum", 10}],
            do: number(dir, name, base)
          )
        ],
        # (an interface has none of these; a device just taken away no more)
        vendor && product && bus && device,
        do: %{vendor: vendor, product: product, bus: bus, device: device, port: Path.basename(dir)}
  end

  defp number(dir, name, base) do
    with {:ok, text} <- File.read(Path.join(dir, name)),
         {n, ""} <- Integer.parse(String.trim(text), base),
         do: n,
         else: (_ -> nil)
  end

  @doc "The first device of a vendor and product, or `{:error, :enodev}`."
  def open(vendor, product) do
    case Enum.find(devices(), &(&1.vendor == vendor and &1.product == product)) do
      nil -> {:error, :enodev}
      device -> open(device)
    end
  end

  @doc "One of `devices/0`."
  def open(%{bus: bus, device: device}) do
    three = &String.pad_leading(Integer.to_string(&1), 3, "0")

    with {:ok, file} <- open_file(~c"/dev/bus/usb/#{three.(bus)}/#{three.(device)}"),
         do: {:ok, %__MODULE__{bus: bus, device: device, file: file}}
  end

  @doc "A control transfer to the device: `:ok`, or `{:error, :epipe}` for a stall, `{:error, :etimedout}`, ..."
  def control_out(%__MODULE__{} = dev, type, request, value, index, data, timeout \\ 1000)
      when type < 0x80 and is_binary(data),
      do: control(dev.file, type, request, value, index, data, timeout)

  @doc "A control transfer from the device, `length` bytes at most: `{:ok, binary}`, or an error as `control_out/7`."
  def control_in(%__MODULE__{} = dev, type, request, value, index, length, timeout \\ 1000)
      when type >= 0x80 and is_integer(length),
      do: control(dev.file, type, request, value, index, length, timeout)
end
