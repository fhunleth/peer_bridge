# SPDX-FileCopyrightText: 2025 Frank Hunleth
#
# SPDX-License-Identifier: Apache-2.0
#
defmodule PeerBridgeTest do
  use ExUnit.Case
  doctest PeerBridge

  @test_timeout 1000

  describe "peer_bridge chain" do
    test "sends and receives data through raw-to-link -> link-to-raw -> cat loopback" do
      # Get the peer_bridge binary path
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])

      # Generate random test data
      test_data = generate_random_data(1024)

      # Start the chain: peer_bridge --raw-to-link -- peer_bridge --link-to-raw -- cat
      # This creates: Elixir <-> peer_bridge (raw-to-link) <-> peer_bridge (link-to-raw) <-> cat
      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: ["--raw-to-link", "--", peer_bridge_path, "--link-to-raw", "--", "cat"]
          ]
        )

      # Send test data through the chain
      Port.command(port, test_data)

      # Receive the data back
      received_data = receive_data(port, byte_size(test_data), @test_timeout)

      # Verify the data matches
      assert received_data == test_data, "Data mismatch after loopback"

      # Clean up
      Port.close(port)
    end

    test "sends and receives data through chain with error_injector passthrough" do
      # Get the binary paths
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])
      error_injector_path = Application.app_dir(:peer_bridge, ["priv", "error_injector"])

      # Generate random test data
      test_data = generate_random_data(1024)

      # Start the chain: peer_bridge --raw-to-link -- error_injector -- peer_bridge --link-to-raw -- cat
      # This creates: Elixir <-> peer_bridge (raw-to-link) <-> error_injector <-> peer_bridge (link-to-raw) <-> cat
      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: [
              "--raw-to-link",
              "--",
              error_injector_path,
              "--",
              peer_bridge_path,
              "--link-to-raw",
              "--",
              "cat"
            ]
          ]
        )

      # Send test data through the chain
      Port.command(port, test_data)

      # Receive the data back
      received_data = receive_data(port, byte_size(test_data), @test_timeout)

      # Verify the data matches (no errors injected, so should be identical)
      assert received_data == test_data,
             "Data mismatch after loopback with error_injector passthrough"

      # Clean up
      Port.close(port)
    end

    test "handles multiple chunks of data" do
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])

      # Test with multiple chunks
      chunks = [
        generate_random_data(256),
        generate_random_data(512),
        generate_random_data(128),
        generate_random_data(1021)
      ]

      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: ["--raw-to-link", "--", peer_bridge_path, "--link-to-raw", "--", "cat"]
          ]
        )

      # Send all chunks
      Enum.each(chunks, fn chunk ->
        Port.command(port, chunk)
      end)

      # Calculate total size
      total_size = Enum.reduce(chunks, 0, fn chunk, acc -> acc + byte_size(chunk) end)

      # Receive all data back
      received_data = receive_data(port, total_size, @test_timeout)

      # Verify the data matches
      expected_data = IO.iodata_to_binary(chunks)
      assert received_data == expected_data, "Data mismatch after multiple chunks"

      Port.close(port)
    end
  end

  describe "error injection and recovery" do
    # Longer timeout for error recovery tests since retransmissions take time
    @error_test_timeout 5000

    test "recovers from single byte modification in forward direction" do
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])
      error_injector_path = Application.app_dir(:peer_bridge, ["priv", "error_injector"])

      test_data = generate_random_data(512)

      # Inject error at position 10 in forward direction (modify byte to 0xAA)
      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: [
              "--raw-to-link",
              "--",
              error_injector_path,
              "--inject-modify",
              "10:170:0",
              "--",
              peer_bridge_path,
              "--link-to-raw",
              "--",
              "cat"
            ]
          ]
        )

      Port.command(port, test_data)
      received_data = receive_data(port, byte_size(test_data), @error_test_timeout)

      # Protocol should detect error and retransmit, so data should match
      assert received_data == test_data, "Data should be recovered after error injection"

      Port.close(port)
    end

    test "recovers from single byte modification in backward direction" do
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])
      error_injector_path = Application.app_dir(:peer_bridge, ["priv", "error_injector"])

      test_data = generate_random_data(512)

      # Inject error at position 25 in backward direction (modify byte to 0x55)
      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: [
              "--raw-to-link",
              "--",
              error_injector_path,
              "--inject-modify",
              "25:85:1",
              "--",
              peer_bridge_path,
              "--link-to-raw",
              "--",
              "cat"
            ]
          ]
        )

      Port.command(port, test_data)
      received_data = receive_data(port, byte_size(test_data), @error_test_timeout)

      assert received_data == test_data, "Data should be recovered from backward error"

      Port.close(port)
    end

    test "recovers from byte deletion in forward direction" do
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])
      error_injector_path = Application.app_dir(:peer_bridge, ["priv", "error_injector"])

      test_data = generate_random_data(512)

      # Delete byte at position 50 in forward direction
      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: [
              "--raw-to-link",
              "--",
              error_injector_path,
              "--inject-delete",
              "50:0",
              "--",
              peer_bridge_path,
              "--link-to-raw",
              "--",
              "cat"
            ]
          ]
        )

      Port.command(port, test_data)
      received_data = receive_data(port, byte_size(test_data), @error_test_timeout)

      assert received_data == test_data, "Data should be recovered after byte deletion"

      Port.close(port)
    end

    test "recovers from byte insertion in forward direction" do
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])
      error_injector_path = Application.app_dir(:peer_bridge, ["priv", "error_injector"])

      test_data = generate_random_data(512)

      # Insert byte 0xFF at position 30 in forward direction
      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: [
              "--raw-to-link",
              "--",
              error_injector_path,
              "--inject-insert",
              "30:255:0",
              "--",
              peer_bridge_path,
              "--link-to-raw",
              "--",
              "cat"
            ]
          ]
        )

      Port.command(port, test_data)
      received_data = receive_data(port, byte_size(test_data), @error_test_timeout)

      assert received_data == test_data, "Data should be recovered after byte insertion"

      Port.close(port)
    end

    test "recovers from multiple errors in same direction" do
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])
      error_injector_path = Application.app_dir(:peer_bridge, ["priv", "error_injector"])

      test_data = generate_random_data(1024)

      # Inject multiple errors in forward direction
      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: [
              "--raw-to-link",
              "--",
              error_injector_path,
              "--inject-modify",
              "15:123:0",
              "--inject-delete",
              "100:0",
              "--inject-insert",
              "200:99:0",
              "--",
              peer_bridge_path,
              "--link-to-raw",
              "--",
              "cat"
            ]
          ]
        )

      Port.command(port, test_data)
      received_data = receive_data(port, byte_size(test_data), @error_test_timeout)

      assert received_data == test_data, "Data should be recovered after multiple errors"

      Port.close(port)
    end

    test "recovers from errors in both directions" do
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])
      error_injector_path = Application.app_dir(:peer_bridge, ["priv", "error_injector"])

      test_data = generate_random_data(768)

      # Inject errors in both forward and backward directions
      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: [
              "--raw-to-link",
              "--",
              error_injector_path,
              "--inject-modify",
              "20:222:0",
              "--inject-modify",
              "40:111:1",
              "--",
              peer_bridge_path,
              "--link-to-raw",
              "--",
              "cat"
            ]
          ]
        )

      Port.command(port, test_data)
      received_data = receive_data(port, byte_size(test_data), @error_test_timeout)

      assert received_data == test_data,
             "Data should be recovered with bidirectional errors"

      Port.close(port)
    end

    test "handles errors with maximum payload size" do
      peer_bridge_path = Application.app_dir(:peer_bridge, ["priv", "peer_bridge"])
      error_injector_path = Application.app_dir(:peer_bridge, ["priv", "error_injector"])

      # COMM_MAX_PAYLOAD_SIZE is 254 bytes
      test_data = generate_random_data(254)

      # Inject error in a full-size payload
      port =
        Port.open(
          {:spawn_executable, peer_bridge_path},
          [
            :binary,
            :exit_status,
            args: [
              "--raw-to-link",
              "--",
              error_injector_path,
              "--inject-modify",
              "5:188:0",
              "--",
              peer_bridge_path,
              "--link-to-raw",
              "--",
              "cat"
            ]
          ]
        )

      Port.command(port, test_data)
      received_data = receive_data(port, byte_size(test_data), @error_test_timeout)

      assert received_data == test_data, "Max payload should recover from errors"

      Port.close(port)
    end
  end

  # Helper functions

  @spec generate_random_data(non_neg_integer()) :: binary()
  defp generate_random_data(size) do
    :crypto.strong_rand_bytes(size)
  end

  @spec receive_data(port(), non_neg_integer(), non_neg_integer()) :: binary()
  defp receive_data(port, expected_size, timeout) do
    start_time = System.monotonic_time(:millisecond)
    receive_data_loop(port, expected_size, timeout, start_time, <<>>)
  end

  @spec receive_data_loop(
          port(),
          non_neg_integer(),
          non_neg_integer(),
          integer(),
          binary()
        ) :: binary()
  defp receive_data_loop(port, expected_size, timeout, start_time, acc) do
    remaining_time = timeout - (System.monotonic_time(:millisecond) - start_time)

    if byte_size(acc) >= expected_size do
      acc
    else
      receive do
        {^port, {:data, data}} ->
          new_acc = <<acc::binary, data::binary>>
          receive_data_loop(port, expected_size, timeout, start_time, new_acc)

        {^port, {:exit_status, status}} ->
          raise "peer_bridge exited with status #{status}, received #{byte_size(acc)}/#{expected_size} bytes"
      after
        max(0, remaining_time) ->
          raise "Timeout waiting for data, received #{byte_size(acc)}/#{expected_size} bytes"
      end
    end
  end
end
