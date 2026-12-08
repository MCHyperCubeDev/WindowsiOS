package org.windowsios.android;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.DnsResolver;
import android.net.LinkProperties;
import android.net.Network;
import android.os.Build;
import android.os.CancellationSignal;

import java.io.IOException;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

final class AndroidDns implements DnsRelay.Resolver {
    private final ConnectivityManager connectivity;

    AndroidDns(Context context) {
        connectivity = context.getSystemService(ConnectivityManager.class);
    }

    @Override public byte[] resolve(byte[] query) throws IOException {
        if (Build.VERSION.SDK_INT >= 29) return resolveSystem(query);
        Network network = connectivity.getActiveNetwork();
        LinkProperties properties = network == null ? null : connectivity.getLinkProperties(network);
        if (properties == null) throw new IOException("No active network");
        if (properties.isPrivateDnsActive()) throw new IOException("Private DNS requires Android 10 or newer");
        for (InetAddress server : properties.getDnsServers()) {
            try (DatagramSocket socket = new DatagramSocket(null)) {
                network.bindSocket(socket);
                socket.connect(new InetSocketAddress(server, 53));
                socket.setSoTimeout(1500);
                socket.send(new DatagramPacket(query, query.length));
                byte[] buffer = new byte[65535];
                DatagramPacket response = new DatagramPacket(buffer, buffer.length);
                socket.receive(response);
                if (response.getLength() < 12 || buffer[0] != query[0] || buffer[1] != query[1])
                    continue;
                return Arrays.copyOf(buffer, response.getLength());
            } catch (IOException ignored) {}
        }
        throw new IOException("Network DNS servers did not answer");
    }

    private byte[] resolveSystem(byte[] query) throws IOException {
        CountDownLatch complete = new CountDownLatch(1);
        AtomicReference<byte[]> answer = new AtomicReference<>();
        CancellationSignal cancellation = new CancellationSignal();
        try {
            DnsResolver.getInstance().rawQuery(null, query, DnsResolver.FLAG_EMPTY,
                Runnable::run, cancellation, new DnsResolver.Callback<byte[]>() {
                    @Override public void onAnswer(byte[] response, int rcode) {
                        answer.set(response);
                        complete.countDown();
                    }

                    @Override public void onError(DnsResolver.DnsException error) {
                        complete.countDown();
                    }
                });
            if (!complete.await(5, TimeUnit.SECONDS) || answer.get() == null)
                throw new IOException("Android DNS resolution failed or timed out");
            return answer.get();
        } catch (InterruptedException exception) {
            Thread.currentThread().interrupt();
            throw new IOException("DNS query interrupted", exception);
        } finally {
            cancellation.cancel();
        }
    }
}
