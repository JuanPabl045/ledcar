import 'dart:async';
import 'dart:io';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';

class BleManager {
  static const _permissionChannel = MethodChannel(
    'com.SmarAudio.ledcar/permissions',
  );
  static const _deviceName = 'LedCar';
  static const _svcUuid = '12345678-1234-1234-1234-123456789abc';
  static const _charUuid = 'abcdefab-cdef-abcd-efab-cdefabcdefab';
  static const _controlStart = 0x7E;
  static const _opHello = 0x01;
  static const _opAck = 0x02;
  static const _opKeepAlive = 0x03;
  static const _opFwVersion = 0x04;
  static const _flagAckRequested = 0x01;

  BluetoothDevice? _device;
  BluetoothCharacteristic? _char;
  int measuredLatencyMs = 40;
  bool _bleScanning = false;
  int _txCount = 0;
  int _lastTxLogMs = 0;
  int _seq = 0;
  int _ackWaitSeq = -1;
  DateTime _lastAckAt = DateTime.fromMillisecondsSinceEpoch(0);
  bool _protocolV2 = false;
  bool _notifyEnabled = false;
  Timer? _keepAliveTimer;
  StreamSubscription<List<int>>? _notifySub;
  String? firmwareVersion;
  int _ledSinceAck = 0;

  // Write guard: prevents BLE backpressure buildup.
  // Only 1 write in flight at a time; latest command always wins.
  bool _writeInFlight = false;
  List<int>? _pendingWrite;

  bool get isConnected => _device != null && (_device?.isConnected ?? false);
  bool get isProtocolV2 => _protocolV2;
  String? get firmware => firmwareVersion;

  StreamSubscription? _scanSub;
  StreamSubscription<BluetoothConnectionState>? _connSub;
  final _connectionController = StreamController<bool>.broadcast();
  Stream<bool> get connectionStream => _connectionController.stream;

  Future<void> _ensureBlePermissions() async {
    if (!Platform.isAndroid) return;
    final granted = await _permissionChannel.invokeMethod<bool>(
      'requestBlePermissions',
    );
    if (granted != true) {
      throw Exception('Permisos BLE denegados');
    }
  }

  Future<void> connect() async {
    if (_bleScanning || isConnected) return;
    await _ensureBlePermissions();
    _bleScanning = true;
    debugPrint('BLE: iniciando scan...');

    try {
      await FlutterBluePlus.startScan(
        withNames: [_deviceName],
        timeout: const Duration(seconds: 15),
      );

      _scanSub = FlutterBluePlus.scanResults.listen((results) async {
        if (results.isEmpty) return;

        final result = results.first;
        debugPrint('BLE: encontrado ${result.device.platformName}');

        await FlutterBluePlus.stopScan();
        _scanSub?.cancel();

        _device = result.device;
        await _device!.connect(autoConnect: false);
        debugPrint('BLE: conectado');

        _connSub?.cancel();
        _connSub = _device!.connectionState.listen((state) {
          if (state == BluetoothConnectionState.disconnected) {
            _char = null;
            _device = null;
            _connectionController.add(false);
            debugPrint('BLE: desconectado (evento GATT)');
          }
        });

        final hasChar = await _discoverCharacteristic();
        if (!hasChar) {
          debugPrint('BLE: no se encontro caracteristica, cerrando conexion');
          await disconnect();
          throw Exception('Caracteristica BLE no encontrada');
        }
        // Request high-priority connection (7.5ms interval instead of 30ms)
        await _device!.requestConnectionPriority(
          connectionPriorityRequest: ConnectionPriority.high,
        );
        await _measureLatency();

        await _setupNotifications();
        _startKeepAlive();
        await _sendHello();

        // Probe write: verifies that commands can actually reach firmware.
        await sendCommand([0x01, 12, 12, 24, 12, 0, 0, 0]);
        debugPrint('BLE: probe enviado');

        _bleScanning = false;
        _connectionController.add(true);
      });

      // Si el timeout expira sin encontrar el dispositivo
      await Future.delayed(const Duration(seconds: 16));
      if (!isConnected) {
        _bleScanning = false;
        debugPrint('BLE: timeout — dispositivo no encontrado');
      }
    } catch (e) {
      _bleScanning = false;
      debugPrint('BLE: error en scan: $e');
      rethrow;
    }
  }

  Future<bool> _discoverCharacteristic() async {
    final services = await _device!.discoverServices();
    final svcTarget = _svcUuid.toLowerCase();
    final chrTarget = _charUuid.toLowerCase();
    for (final s in services) {
      if (s.serviceUuid.toString().toLowerCase() == svcTarget) {
        for (final c in s.characteristics) {
          if (c.characteristicUuid.toString().toLowerCase() == chrTarget) {
            _char = c;
            debugPrint('BLE: caracteristica encontrada');
            return true;
          }
        }
      }
    }
    debugPrint('BLE: caracteristica NO encontrada — verifica los UUIDs');
    return false;
  }

  Future<void> _setupNotifications() async {
    await _notifySub?.cancel();
    _notifySub = null;
    _notifyEnabled = false;
    if (_char == null) return;
    if (!(_char!.properties.notify || _char!.properties.indicate)) {
      debugPrint('BLE: caracteristica sin notify/indicate');
      return;
    }
    try {
      await _char!.setNotifyValue(true);
      _notifyEnabled = true;
      _notifySub = _char!.onValueReceived.listen(_handleNotify);
      debugPrint('BLE: notify habilitado');
    } catch (e) {
      debugPrint('BLE: no se pudo habilitar notify: $e');
    }
  }

  void _handleNotify(List<int> value) {
    if (value.isEmpty) return;
    if (value[0] != _controlStart || value.length < 4) return;
    final opcode = value[1] & 0xFF;
    final seq = value[2] & 0xFF;
    final status = value[3] & 0xFF;
    if (opcode == _opAck) {
      _ackWaitSeq = -1;
      _lastAckAt = DateTime.now();
      _ledSinceAck = 0;
      debugPrint('BLE: ACK seq=$seq status=$status');
      return;
    }
    if (opcode == _opFwVersion && value.length >= 8) {
      final major = value[4] & 0xFF;
      final minor = value[5] & 0xFF;
      final patch = value[6] & 0xFF;
      firmwareVersion = '$major.$minor.$patch';
      _protocolV2 = true;
      debugPrint('BLE: firmware v$firmwareVersion');
      return;
    }
    if (opcode == _opHello) {
      _protocolV2 = true;
      debugPrint('BLE: HELLO ACK seq=$seq status=$status');
    }
  }

  Future<void> _sendHello() async {
    if (!_notifyEnabled) return;
    final seq = _nextSeq();
    final frame = _buildControlFrame(
      opcode: _opHello,
      seq: seq,
      flags: _flagAckRequested,
    );
    await sendCommand(frame, control: true);
  }

  void _startKeepAlive() {
    _keepAliveTimer?.cancel();
    _keepAliveTimer = Timer.periodic(const Duration(seconds: 3), (_) async {
      if (!isConnected || !_notifyEnabled) return;
      if (!_protocolV2) return;
      final seq = _nextSeq();
      final wantsAck = _ledSinceAck >= 20;
      final flags = wantsAck ? _flagAckRequested : 0;
      if (wantsAck) _ackWaitSeq = seq;
      final frame = _buildControlFrame(
        opcode: _opKeepAlive,
        seq: seq,
        flags: flags,
      );
      await sendCommand(frame, control: true);
    });
  }

  Future<void> _measureLatency() async {
    try {
      final t0 = DateTime.now().millisecondsSinceEpoch;
      await _device!.readRssi();
      final rtt = DateTime.now().millisecondsSinceEpoch - t0;
      measuredLatencyMs = (rtt / 2).round().clamp(10, 100);
      debugPrint('BLE: latencia medida = ${measuredLatencyMs}ms');
    } catch (e) {
      debugPrint('BLE: no se pudo medir latencia, usando default 40ms');
    }
  }

  Future<void> sendCommand(
    List<int> bytes, {
    bool control = false,
  }) async {
    if (!isConnected) return;
    if (_char == null) {
      final recovered = await _discoverCharacteristic();
      if (!recovered) return;
    }
    if (_char == null) return;

    final payload = List<int>.from(bytes);
    if (!control && _protocolV2 && payload.length >= 8) {
      final seq = _nextSeq();
      final flags = _shouldRequestAck() ? _flagAckRequested : 0;
      if (flags != 0) _ackWaitSeq = seq;
      payload[6] = seq & 0xFF;
      payload[7] = flags & 0xFF;
    }

    // Latest-wins: si ya hay un write en vuelo, solo guardar el más reciente.
    if (_writeInFlight) {
      _pendingWrite = payload;
      return;
    }

    _writeInFlight = true;
    await _doWrite(payload);

    // Después del write, enviar el comando pendiente más reciente (si existe).
    while (_pendingWrite != null) {
      final next = _pendingWrite!;
      _pendingWrite = null;
      await _doWrite(next);
    }
    _writeInFlight = false;
  }

  Future<void> _doWrite(List<int> bytes) async {
    try {
      await _char!.write(bytes, withoutResponse: true);
      _txCount++;
      // If using protocol v2 and this is a regular LED command, track since-last-ACK
      if (_protocolV2 && bytes.isNotEmpty && bytes[0] != _controlStart) {
        _ledSinceAck++;
      }
      final nowMs = DateTime.now().millisecondsSinceEpoch;
      if (_txCount % 50 == 0 || (nowMs - _lastTxLogMs) > 2000) {
        _lastTxLogMs = nowMs;
        final br = bytes.length >= 5 ? bytes[4] : -1;
        debugPrint('BLE: TX ok x$_txCount (br=$br)');
      }
    } catch (e) {
      debugPrint('BLE: write error: $e');
      try {
        await _char!.write(bytes, withoutResponse: false);
        _txCount++;
      } catch (e2) {
        debugPrint('BLE: fallback write error: $e2');
      }
    }
  }

  Future<void> disconnect() async {
    _bleScanning = false;
    await _connSub?.cancel();
    _connSub = null;
    await _notifySub?.cancel();
    _notifySub = null;
    _keepAliveTimer?.cancel();
    _keepAliveTimer = null;
    _protocolV2 = false;
    _notifyEnabled = false;
    firmwareVersion = null;
    await _device?.disconnect();
    _device = null;
    _char = null;
    _connectionController.add(false);
    debugPrint('BLE: desconectado');
  }

  int _nextSeq() {
    _seq = (_seq + 1) & 0xFF;
    return _seq;
  }

  bool _shouldRequestAck() {
    if (!_notifyEnabled || !_protocolV2) return false;
    if (_ackWaitSeq >= 0) {
      final elapsed = DateTime.now().difference(_lastAckAt).inSeconds;
      if (elapsed > 5) {
        debugPrint('BLE: ACK timeout seq=$_ackWaitSeq');
        _ackWaitSeq = -1;
      }
      return false;
    }
    return _ledSinceAck >= 20;
  }

  List<int> _buildControlFrame({
    required int opcode,
    required int seq,
    int flags = 0,
    List<int>? payload,
  }) {
    final data = List<int>.filled(8, 0);
    data[0] = _controlStart;
    data[1] = opcode & 0xFF;
    data[2] = seq & 0xFF;
    data[3] = flags & 0xFF;
    final extra = payload ?? const [];
    for (var i = 0; i < extra.length && i < 4; i++) {
      data[4 + i] = extra[i] & 0xFF;
    }
    return data;
  }

  void dispose() {
    _scanSub?.cancel();
    _connSub?.cancel();
    _connectionController.close();
  }
}
