package org.windowsios.android;

import java.io.Closeable;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.Arrays;
import java.util.Set;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

final class DnsRelay implements Closeable {
    interface Resolver {
        byte[] resolve(byte[] query) throws IOException;
    }

    private final DatagramSocket udp;
    private final ServerSocket tcp;
    private final Resolver resolver;
    private final Set<Socket> clients = ConcurrentHashMap.newKeySet();
    private final ThreadPoolExecutor workers = new ThreadPoolExecutor(4, 4, 0,
        TimeUnit.SECONDS, new ArrayBlockingQueue<>(32));
    private volatile boolean closed;

    DnsRelay(Resolver resolver) throws IOException {
        this.resolver = resolver;
        udp = new DatagramSocket(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), 0));
        ServerSocket listener = new ServerSocket();
        try {
            listener.bind(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), udp.getLocalPort()));
        } catch (IOException exception) {
            udp.close();
            listener.close();
            throw exception;
        }
        tcp = listener;
        new Thread(this::receiveUdp, "Guest-DNS-UDP").start();
        new Thread(this::receiveTcp, "Guest-DNS-TCP").start();
    }

    int port() {
        return udp.getLocalPort();
    }

    private byte[] answer(byte[] query) {
        try {
            byte[] response = resolver.resolve(query);
            if (response == null || response.length < 12 || response.length > 65535 ||
                (response[2] & 0x80) == 0) throw new IOException("Invalid DNS response");
            response[0] = query[0];
            response[1] = query[1];
            return response;
        } catch (IOException | RuntimeException exception) {
            byte[] failure = new byte[12];
            failure[0] = query[0];
            failure[1] = query[1];
            failure[2] = (byte)(0x80 | (query[2] & 0x79));
            failure[3] = (byte)0x82;
            return failure;
        }
    }

    private void receiveUdp() {
        byte[] buffer = new byte[65535];
        while (!closed) {
            try {
                DatagramPacket packet = new DatagramPacket(buffer, buffer.length);
                udp.receive(packet);
                if (packet.getLength() < 12 || (buffer[2] & 0x80) != 0) continue;
                byte[] query = Arrays.copyOf(buffer, packet.getLength());
                InetSocketAddress sender = new InetSocketAddress(packet.getAddress(), packet.getPort());
                try {
                    workers.execute(() -> {
                        byte[] response = answer(query);
                        try {
                            udp.send(new DatagramPacket(response, response.length, sender));
                        } catch (IOException ignored) {}
                    });
                } catch (RejectedExecutionException ignored) {}
            } catch (IOException exception) {
                if (!closed) close();
            }
        }
    }

    private void receiveTcp() {
        while (!closed) {
            try {
                Socket client = tcp.accept();
                clients.add(client);
                try {
                    workers.execute(() -> {
                        try (Socket connection = client) {
                            connection.setSoTimeout(5000);
                            DataInputStream input = new DataInputStream(connection.getInputStream());
                            DataOutputStream output = new DataOutputStream(connection.getOutputStream());
                            while (!closed) {
                                int length = input.readUnsignedShort();
                                if (length < 12) return;
                                byte[] query = new byte[length];
                                input.readFully(query);
                                if ((query[2] & 0x80) != 0) return;
                                byte[] response = answer(query);
                                output.writeShort(response.length);
                                output.write(response);
                                output.flush();
                            }
                        } catch (IOException ignored) {
                        } finally {
                            clients.remove(client);
                        }
                    });
                } catch (RejectedExecutionException exception) {
                    client.close();
                    clients.remove(client);
                }
            } catch (IOException exception) {
                if (!closed) close();
            }
        }
    }

    @Override public void close() {
        closed = true;
        udp.close();
        try {
            tcp.close();
        } catch (IOException ignored) {}
        for (Socket client : clients) {
            try {
                client.close();
            } catch (IOException ignored) {}
        }
        workers.shutdownNow();
    }
}
