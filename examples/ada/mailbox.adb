with Ada.Text_IO; use Ada.Text_IO;

procedure Mailbox is
   protected Slot is
      entry Send (Value : Integer);
      entry Receive (Value : out Integer);
      function Count return Natural;
   private
      Full : Boolean := False;
      Item : Integer := 0;
      Delivered : Natural := 0;
   end Slot;

   protected body Slot is
      entry Send (Value : Integer) when not Full is
      begin
         Item := Value;
         Full := True;
      end Send;

      entry Receive (Value : out Integer) when Full is
      begin
         Value := Item;
         Full := False;
         Delivered := Delivered + 1;
      end Receive;

      function Count return Natural is
      begin
         return Delivered;
      end Count;
   end Slot;

   task Consumer;
   task Producer;

   task body Consumer is
      Value, Sum : Integer := 0;
   begin
      for I in 1 .. 1000 loop
         Slot.Receive (Value);
         Sum := Sum + Value;
      end loop;
      Put_Line ("Received " & Natural'Image (Slot.Count));
      Put_Line ("Sum " & Integer'Image (Sum));
   end Consumer;

   task body Producer is
   begin
      for I in 1 .. 1000 loop
         Slot.Send (I);
      end loop;
   end Producer;
begin
   null; -- The enclosing procedure waits for both tasks.
end Mailbox;
